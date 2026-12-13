# Adversarial review: the SQL engine and the containers

Status: in progress. Started 2026-12-09.

Ten rounds of adversarial review over the containers (Multimap, Map, Set, Vector, the RowId
Multimap of heap tables) and the SQL engine (storage, transactions, executor, catalog, msqld,
the C API). The method is the store series' (docs/store-spec.md, Part E): a read-only reviewer
names candidates with a reproduction; each is confirmed by a test that fails before the fix,
or is listed as not reproduced. Fixes from reading the code alone are marked so.

Each round lists: reproduced and fixed; fixed from the code; not reproduced (the test kept);
open.

| Round | Focus |
|---|---|
| Q-R1 | Multimap |
| Q-R2 | Map, Set, Vector against docs/ctr-api-design.md: batches, upsert_sorted, cursors |
| Q-R3 | the RowId Multimap (weights, RIDs, the tail gap), clustered tables |
| Q-R4 | SQL storage: heap and index consistency under DML |
| Q-R5 | transactions, savepoints, Database::open and CHECKPOINT |
| Q-R6 | the executor against PostgreSQL: NULLs, joins, aggregates, windows |
| Q-R7 | catalog and DDL |
| Q-R8 | large values, dense rows, ALTER over filled tables |
| Q-R9 | msqld and the wire protocol under misuse |
| Q-R10 | the C API, bindings, cursors, prepared statements |

Series 2 (Q-R11–Q-R20, 2026-12-09) has its foci in its sections. Series 3 (Q-R21–Q-R30,
from 2026-12-11) reviews what came after it:

| Round | Focus |
|---|---|
| Q-R21 | COPY: text, CSV, binary, FREEZE, the server's files, msqld's CopyIn and CopyOut |
| Q-R22 | the regex engine, SIMILAR TO, regexp_* (F65) |
| Q-R23 | json and jsonb: input, output, operators |
| Q-R24 | jsonpath, the SQL/JSON query functions, JSON_TABLE |
| Q-R25 | GIN indexes and the planner's use of them |
| Q-R26 | temporary tables, NOTIFY and LISTEN, the session registry, pg_stat_activity |
| Q-R27 | settings: set_config, RESET, SET LOCAL, search_path's $user |
| Q-R28 | V7's types: records, ADTs, eqrel, choice, dldiff |
| Q-R29 | the C API and the packages: COPY's callbacks, re-entry |
| Q-R30 | F79–F84: LIKE, TABLE, defaults, datetime punctuation, subtransactions |

## Q-R1. Multimap (2026-12-09)

Reproduced and fixed (tests in tests/unit/ctr_multimap_test.cpp):

- A values chunk moved by next() or prev() inside a leaf lost its run's place: next() set the
  run's start in the leaf to 0, prev() left the run's size at 0. values() returned the previous
  key's values (or none), entry_offset_in_chunk() and chunk_size() were wrong, next_chunk()
  wrapped around. The run's part in the leaf is computed from the position in the leaf and the
  offset in the run after every move.
- current_value() and is_found() of a values chunk past its run (an empty run, next() to the
  run's end) read the next key's first value. EOF error and false.
- next() of a values chunk at the end of a leaf's values dereferenced a null chunk (a crash):
  the generic forward ride compared the chunk's offset in its run with the leaf's size. It
  compares the position in the leaf; next() past the run's end is null, as the other chunks'.
- upsert(key, producer) took any producer: another key (the order of keys broken: contains()
  of the next key false), or none (a found entry removed, "updated" returned). The producer
  writes the key's entry, first and once; INVALID_ARGUMENT otherwise, the old entry kept.
- A batch's structure was not checked: symbols the columns lacked were read past the columns'
  ends; values before the first key joined the run of the key before the batch's place (an
  insert_entries() before 5 added to key 1's run; prepend made values of no key).
  FLCtrBatchInput::check() existed and was never called (and hid the base's const one). The
  batch provider checks every buffer's structure against its columns; Multimap's batches
  (append, prepend, insert, upsert) start with a key. INVALID_ARGUMENT, nothing inserted.
  Multimap<RowId> continues its terminal entry with values, by its own buffer: the key rule is
  the public Multimap's, not the provider's. Cost: a check of a buffer, not of an entry (the
  columns' sizes and one rank of the structure's runs), not measured.
- remove_from() and remove_before() returned true when they removed nothing; false (as
  remove_all()).

Fixed from the code:

- remove_keys() (the L3 erase() and clear()) reserved as an insert: in a full store a removal
  by position was refused while one by key went through. It reserves as the removals.

Not reproduced: upserts and range removals of absent keys between two leaves' keys (find()
stops after a leaf's last key there) agree with the model (Varchar keys, runs of 10^4); the
test is kept.

## Q-R2. Map, Set, Vector (2026-12-09)

Reproduced and fixed (tests in tests/unit/ctr_review_test.cpp):

- upsert_sorted() viewed its key in the source's element: a source of values (a transform's
  strings) gave a temporary, and the key dangled (keys out of order reported, garbage
  inserted). The key is owned.
- upsert_sorted() checked the order only inside a run of new keys: {20, 5} over a set with
  20, {20, 20}, {5, 20, 15} were accepted (7.4 says INVALID_ARGUMENT). The source's previous
  key is kept (a run's last one after the run) and each key is checked after it.
- A batch of Set<FixedArray<16>> was not checked for order: ordered_batches() asked for
  three_way_comparable keys, and FixedArray has < and no <=>. It asks for <.
- Vector::set() past the end wrote past the leaf's data (a fixed-size value into the leaf's
  padding; Varchar's offsets out of bounds, an assertion in dev builds). INVALID_ARGUMENT
  before the mutation.
- A key or value larger than a leaf failed the snapshot in Set::upsert() and Vector::set()
  (Map refused it before the mutation). The same check: the entry is tried on an empty leaf
  when it is larger than an eighth of a leaf (ctr_view_data_size() moved to the shared
  leaf part).
- Map::with_value() of a new key inserted the function's view, which may be of the same
  leaf: the insert shifted the leaf under it (packed checks panic). Owned, as for a found key.
- Map::insert(before, ...) and Set::insert(before, ...) of a `before` the container has threw
  a generic error; Set's inside the mutation, failing the snapshot. INVALID_ARGUMENT before
  the mutation; Map checks `before`'s type as Set does.

Fixed from the code:

- Map::with_value() removing (the function returns nothing) reserved as an insert; in a full
  store it was refused while remove_key() went through. It reserves as the removals.

Open:

- An entry larger than a leaf in a batch (append, insert of Map, Set, Vector) still fails the
  snapshot: the tree's error comes from the leaf list the insertion builds, after the batch's
  first part went in, and the undo of ctr_insert_batch() is for the producer's errors. A check
  of a buffer's entries before the tree sees them needs each column's sizes per entry (a
  container hook).
- build() is not atomic (an empty container stays when the source throws); L3–L5 throw where
  section 10 says Expected. Contract questions, not changed.

## Q-R3. The RowId Multimap and table storage (2026-12-09)

Reproduced and fixed:

- ALTER TABLE's rewrite (ADD COLUMN with a default or NOT NULL, DROP COLUMN) gave the rows
  RIDs from 1 again and the table its first RID again: T2's guarantees (stable, never given
  twice) broken. The rewrite appends runs of consecutive RIDs at their RIDs and keeps the old
  next RID: Multimap<RowId>::advance_next_rid() grows the tail gap (the terminal entry's
  weight; made in an empty heap). Test: sql_test.cpp "sql: ALTER TABLE keeps the rows' RIDs"
  (RIDs read by sql::Inspection from the database's file).
- A scan()'s function that changed the heap panicked (packed checks: a leaf's zones shifted
  under the scan's frame) or read stale frames. The scan marks the container as mid-operation:
  the function's mutation is CONFLICT, before anything changes (as a batch producer's).
  Test: ctr_rowid_multimap_test.cpp.

Fixed from the code:

- remove(from, to) of RIDs reserved as an insert (a heap's TRUNCATE in a full store refused
  while remove(rid) went through); it reserves as the removals.
- update() kept its found entry's chunk through its own mutation (remove() released it); it
  is released first.

Checked and found to hold (the reviewer's list): RID arithmetic at RID 1, the terminal entry,
removals of the first, middle, last and all rows, appends after removing everything, reads
of 0, of gaps, of deleted RIDs and of next_rid(); scans from 0, a gap, a deleted RID, past the
end; a producer that adds nothing or throws after a part went in; the engine's next RID
after a rollback and a ROLLBACK TO; clustered keys at INT64's ends.

## Q-R4. SQL storage under DML (2026-12-09)

Reproduced and fixed:

- Long index keys crashed or hung the process: a Set<Varchar> branch node holds a few keys
  of 2 KB and one of 4 KB, and a branch of one key cannot split (each split made a root of
  one child): the tree grew without end (CREATE INDEX over two 4 KB keys, 100% CPU), past the
  rides' 32 levels (an assertion at 2 KB keys repeated), or a segfault (a second 4 KB key).
  A keyed container (Map, Set, Multimap) refuses a key longer than a quarter of a new
  branch's streams less 256 bytes (ctr_max_key_bytes(): about 1.7 KB with the memory store's
  8 KB nodes), INVALID_ARGUMENT before anything changes: single inserts, upserts and batches
  (ordered_batches() takes the bound; keys up to 256 bytes are not measured). The SQL engine
  reports it as PostgreSQL's 54000. Tests: ctr_review_test.cpp "Set<Varchar> of long keys",
  "... of the largest length" (400 keys of the largest length, inserted, found, removed),
  sql_test.cpp, tests/sql/slt/review_q4.test.
- RETURNING's subqueries read the statement's own writes (DELETE and UPDATE after each row,
  INSERT after all rows); PostgreSQL's read the table as the statement found it. RETURNING
  is computed before the writes.

Open:

- ON CONFLICT DO UPDATE's SET and WHERE (and its RETURNING) subqueries read the rows the
  statement changed before (PostgreSQL: the statement's snapshot). The rows are decided one
  at a time against the live table (conflicts with the statement's own rows are 21000); a
  read of the statement's start needs a snapshot the executor's reads can be given.
- Keys between the bound (about 1.7 KB) and PostgreSQL's 2704 bytes are refused where
  PostgreSQL takes them: larger branch nodes for an index of long keys would raise it.
- Found on the way, not storage: data-modifying CTEs (WITH d AS (DELETE ... RETURNING *)),
  `arr IN ('{2}', ...)` on an array column, `SET arr[1000] = ...` are not supported.

## Q-R5. Transactions, savepoints, Database::open and CHECKPOINT (2026-12-09)

Reproduced and fixed:

- A statement that does not parse did not abort a transaction (only a bind or run error
  did): `BEGIN; INSERT ...; selec 1; INSERT ...; COMMIT` committed both inserts, in msql, over
  msqld's Query and Parse, and in Database::exec. With the statements the engine does not
  parse (ABORT, COMMIT AND CHAIN, SET LOCAL) this was a silent commit of what the user meant
  to roll back. Database::fail_transaction() aborts it; exec, msql and msqld call it.
- A READ ONLY transaction was made read-write after a query (SET TRANSACTION READ WRITE,
  SET transaction_read_only, set_config) or in a savepoint; SET TRANSACTION ISOLATION LEVEL
  after a query was taken. PostgreSQL's 25001 checks: a query fixes the modes; a savepoint
  cannot make a read-only transaction read-write, nor change the isolation or deferrable.
- SET was not undone by ROLLBACK or ROLLBACK TO (only the search path was): the settings are
  kept at BEGIN and at each savepoint.
- msqld took SAVEPOINT, RELEASE and ROLLBACK TO in a multi-statement Query's implicit
  transaction (PostgreSQL: 25P01).
- CHECKPOINT in a transaction block was 25001 for a file database (PostgreSQL runs it): it is
  written when the transaction ends, with what it committed.
- CHECKPOINT did not fsync the file before the rename, nor the directory after: a power loss
  could leave neither the old file nor the new one. (Traced, not reproduced.)

Tests: sql_test.cpp "transactions' errors, modes and settings", "CHECKPOINT in a transaction
block writes at its end"; tests/msqld/msqld_test.py.

Not changed: a UNIQUE key's index OID is given at a session's first ask, so it can differ
after a reopen (storage.cpp, as designed); cursors opened after a savepoint survive ROLLBACK
TO it (documented, docs/sql-session-messages-design.md).

Open: SET LOCAL and set_config(..., true) (undone at the transaction's end), ABORT, COMMIT
AND CHAIN, ROLLBACK AND CHAIN are not parsed (now an aborting syntax error).

## Q-R6. The executor against PostgreSQL (2026-12-09)

Reproduced and fixed (tests/sql/slt/review_q6.test):

- A row's IS NULL and IS NOT NULL tested the row value, not its fields: `(null, null) IS
  NULL` was false, `(1, null) IS NOT NULL` true. PostgreSQL's: IS NULL when every field is
  null, IS NOT NULL when none is.
- Numeric `^`, power, sqrt, exp, ln were computed in double, 15 digits:
  `3::numeric ^ 40` was 12157665459056900000. An integer power is exact (numeric
  multiplication, while the 38 digits fit); the others are computed in binary128 (33
  digits; libquadmath) and rounded to PostgreSQL's scales (numeric_sqrt's sweight,
  numeric_exp's and numeric_ln's estimated weights). The errors are PostgreSQL's: zero to
  a negative power, a negative number to a non-integer power (2201F).
- Float arithmetic and input did not report overflow and underflow: `1e308::float8 * 10`
  was Infinity, `1e-300 * 1e-300` 0, `'1e39'::float4` Infinity, `'1e-50'::float4` 0,
  `sum()` of two 1e308 Infinity. 22003, as float_overflow_error / float_underflow_error and
  float4in / float8in. An infinite operand still gives Infinity.
- array_agg(DISTINCT x) and string_agg(DISTINCT ...) kept their input's order; PostgreSQL
  sorts a DISTINCT aggregate's input, so the result is in the value's order (NULLs last).
- float4 to numeric took float8's 15 digits (0.1::float4::numeric was 0.100000001490116);
  PostgreSQL's FLT_DIG, 6.

Open:

- An aggregate whose arguments use only an outer query's columns belongs to the outer
  query in PostgreSQL (`SELECT (SELECT sum(t.a) FROM u) FROM t` is one row, the sum); the
  binder makes it the subquery's (three rows, or 42803 "must appear in the GROUP BY"). The
  aggregate must be bound in the outer scope and read from the subquery as an outer
  column.
- Numeric results past 38 digits are an overflow (the coefficient is 128 bits); PostgreSQL's
  numeric has up to 1000 digits after the point.
- Found on the way, not wrong results: ROLLUP/CUBE/GROUPING SETS, FETCH WITH TIES, named
  WINDOW, percentile_*, LIKE ALL are not supported; max(bool) is accepted.

## Q-R7. Catalog and DDL (2026-12-09)

Reproduced and fixed (tests/sql/slt/review_q7.test; sql_test.cpp "a CHECK after a rename and
keys' names, reopened"):

- A view cycle (CREATE OR REPLACE VIEW v1 AS ... FROM v2, v2 reading v1) segfaulted any query
  of it, and in a file database every catalog query (information_schema.columns) after a
  reopen. The binder keeps the views it is in: PostgreSQL's 42P17; the catalog skips the
  views that do not bind.
- DROP and RENAME COLUMN found the views reading the column by a regex of its name over
  their SQL: a name with regex characters (`"x("`) aborted the process (std::regex_error);
  string literals and other tables' columns of the name counted (a false 2BP01, and CASCADE
  dropped views that do not read the column); `SELECT *` views were not seen (their column
  changed under the views over them). The readers are now found by binding the table's
  views before and after the change: a view that no longer binds, or whose columns change,
  reads the column.
- Keys' names were not checked against the schema's relations: `CREATE TABLE t(a int
  UNIQUE)` with an index t_a_key elsewhere, `CREATE TABLE t_pkey`, `CREATE INDEX t_pkey`,
  two constraints of one name: two rows of a name in pg_class (sometimes one OID), DROP
  INDEX of the wrong one. A key's name taken in the schema is 42P07 (relations see the keys'
  names too); one twice in a table 42710; an unnamed key is numbered past the table's own
  (t_a_key1).
- A CHECK naming its table (`CHECK (t.c > 0)`) made the table unusable after a rename
  (every INSERT: missing FROM-clause entry for "t"). The columns' qualifiers are dropped
  once the CHECK is bound, and at a load.
- A DEFAULT with a subquery was taken (PostgreSQL: 0A000), its relation's drop then broke
  inserts.

Open:

- An unnamed key whose name another relation has is refused (42P07); PostgreSQL numbers it
  (t_a_key1). The name is made again from the table's SQL at each load, so a number chosen
  against other relations would not be kept.
- `SELECT *` views take the columns ADD COLUMN gives the table (PostgreSQL's view keeps the
  columns it was made with: the star is expanded at CREATE VIEW). RENAME COLUMN of a column a
  view reads is refused (0A000), PostgreSQL renames it in the view.
- A view's references are qualified by a flat list of the query's CTE names: a table named
  like a CTE anywhere in the view stays unqualified (it follows search_path, and its DROP is
  not refused); subqueries in a view's ORDER BY and LIMIT are not dependencies.
- `schema.table.column` in a view breaks after the table's rename.
- A CHECK added by ALTER after a rename is named from the old name after a reload (the
  ALTERs are replayed under the CREATE's name); NOT NULL constraints' names follow renames.
- Messages: CREATE UNIQUE INDEX over duplicates has no DETAIL; CREATE INDEX on a view is
  42P01 (PostgreSQL 42809); CREATE TABLE pg_catalog.x is taken; ALTER INDEX of a key's index
  RENAME is 42P01; pg_index.indkey prints as an array.

## Q-R8. Large values, dense rows, ALTER on filled tables (2026-12-09)

Reproduced and fixed (tests/sql/slt/review_q8.test):

- A table of more than 65535 columns read back wrong values (`0 | NULL | NULL`): a row keeps
  its column count in 16 bits (dense_row.cpp). PostgreSQL's limits are now checked: 1600
  columns a table (CREATE, ALTER ADD COLUMN) and 32 an index or key, 54011.
- Values had no 1 GB bound: `lpad('', 2147483647, 'x')` ended in std::bad_alloc (the
  process aborted), `||` made 2 GB strings and length() printed them as int4. `||`, concat,
  concat_ws, lpad, rpad, repeat and string_agg refuse a result over 1 GB - 1 (54000) before
  making it.
- UPDATE and DELETE without a usable index read the whole table, moved-out values included:
  a one-row UPDATE of a table of 1000 1 MB values took 1.9 s and 2 GB. On a table with moved
  values the rows WHERE hits are found first, reading only WHERE's columns, and only they are
  read whole (300 rows of 1 MB: UPDATE 10 ms).

Not changed:

- ADD COLUMN ... DEFAULT clock_timestamp() gives every row one value: clock_timestamp is
  bound as now() (there is no volatile function yet; random() is F31).
- octet_length of a char(n) counts the trimmed text; varchar(n) over 10485760 is taken.

The reviewer found the large values freed on UPDATE, DELETE, DROP COLUMN, TRUNCATE, DROP
TABLE and rollbacks, the row thresholds, long keys after Q-R4, queries over large values,
clustered tables at the int64 extremes, and ALTERs in savepoints and across reopens correct.

## Q-R9. msqld and pgwire misuse (2026-12-09)

Reproduced and fixed (tests/msqld/msqld_test.py review_q9 and scram_and_tls;
tests/sql/slt/review_q9.test):

- A query nesting deeply (1000 parentheses, 50000 NOT, 20000 `1+`, 3000 `array[`) overflowed
  the session fiber's stack and killed the server, every session with it. A lexical check
  before the parser (200 levels of parentheses, brackets and prefix operators) and
  PostgreSQL's check_stack_depth in the binder and eval (2 MB below the entry's frame) give
  54001.
- An unauthenticated client's message was buffered up to 1 GB (with --memory the server
  died); any session's message of an unknown type was read whole before it was refused.
  Authentication messages are bounded at 64 KB (PG_MAX_AUTH_TOKEN_LENGTH), and a session's
  message types are checked from the type byte.
- A session's failed SET, SHOW or Describe aborted another session's open transaction, and
  saw its 25P02 (the settings-only statements run without the lock, on the database that
  holds that transaction). Database::set_detached: such statements neither see nor abort
  it. A transaction's mode SET outside a transaction has no effect (it stuck).
- Two portals of one prepared statement shared its run: a second Bind reset the first
  (wrong rows from the first after). A portal bound while another of the statement is open
  runs a statement of its own.
- NUL bytes and invalid UTF-8 in queries and text parameters were taken (a NUL cut the error
  fields a client parses; invalid names reached the catalog): 22021. A NUL inside a Query
  message is an ERROR, the session goes on (was FATAL).
- A portal outlived a COMMIT executed in the same extended batch.
- A CancelRequest sent while the session was idle cancelled its next lock wait.
- Bind with more parameters than the statement has was taken (08P01).
- Parse and Bind counts of 32768..65535 were refused (read as signed).

Open:

- The parser takes about 150 bytes of memory a byte of query text (100 MB of text: 15 GB).
- A client that stops reading results while its statement holds the database blocks every
  other session (they time out, 55P03) until it disconnects; there is no write timeout, and
  idle_in_transaction_session_timeout is not applied.
- Two named statements of SQL EXECUTE and a protocol portal of one statement still share it.
- No startup or authentication timeout (idle connections cost about 20 KB each).

## Q-R10. The C API, the bindings, cursors and prepared statements (2026-12-09)

Reproduced and fixed (tests/capi "capi: review Q-R10" and "capi: databases on eight threads
compile at once"; tests/bindings python and node, compared with PostgreSQL):

- A statement re-planned after DDL kept its bound values of the old parameter types: a text
  value read as an array crashed (`coalesce($1, c)` with c changed from text to int4[]);
  milder cases gave wrong rows or XX000. The values are converted to the new plan's types
  (settle_params after a re-bind); EXECUTE converts its arguments after its target
  re-binds.
- The JIT is one per process, and its LLVM context and module counter were used without a
  lock: databases on two threads compiling at once crashed in LLVM. A compile and a code's
  removal hold the JIT's mutex.
- The prepare/tail loop and msql_exec split `SELECT 1 /* /* */; SELECT 2; */; SELECT 3`
  differently: statement_end nests comments (as PostgreSQL does), the grammar did not, and
  the loop dropped a statement. parse_sql blanks a text's comments when one nests.
- A statement that did not parse, prepared in a transaction, did not abort it (a later
  COMMIT kept its writes).
- msql_open took a path whose directory cannot take files; the data was lost at the first
  checkpoint or close. A new database's directory is checked at open.
- Misuse returns (NULL text, NULL out-parameter, a blob without an address) left the
  previous call's error on the handle (Node showed an unrelated syntax error for
  `prepare('')`); msql_bind_text's 22021 kept the previous error's DETAIL.
- Python's execute and Node's query with parameters ran a script's first statement before
  refusing the script (42601); now nothing runs, as psycopg and node-postgres.
- Java: Connection.close() left its open statements, and with them the native database,
  alive (about 5 MB a connection with a 4 MB table). It closes them.

Open:

- A statement that outlives msql_close keeps its engine; stepping it and finalizing it
  writes that engine's state over a file another handle has reopened and committed to
  since (no file lock). Node's Statement runs after Database.close() without an error.
- A script without parameters in Python and Node is not atomic: the simple-query protocol
  runs it as one implicit transaction in PostgreSQL, the packages statement by statement.
- msql_column_count and msql_column_name before the first step after DDL describe the old
  plan; names taken before the re-plan point at freed strings.

## Q-R11. Window functions, CTEs, set operations (2026-12-09)

Differential against PostgreSQL 18: 1700 random window queries (ROWS/RANGE/GROUPS, every bound,
NULLs, partitions, ranking/offset/value functions) and 800 random nested set operations
agreed; about 250 hand cases on CTEs and WITH RECURSIVE agreed but for the following.

Reproduced and fixed (tests/sql/slt/review_q11.test):

- `array_agg(...) OVER (...)` crashed (msqld: a garbage message, then a spinning server): a
  window aggregate's value viewed its state's text, which grows and is reset per
  partition. The row owns a copy. string_agg over a window is 0A000 (was 42809, "not an
  aggregate").
- WITH RECURSIVE with a column list longer than its query's columns crashed or padded with
  NULLs; a shorter list dropped the rest. 42P10, and a short list names the first columns.
- A recursive term of a type other than the anchor's was cast back each step: wrong rows,
  or an endless loop (`'ab'::varchar(2)` grown by `|| 'c'`; `n + 0.4` from an integer),
  which on msqld held every session. 42804, as PostgreSQL (typmods too). An integer of
  another width is still cast back, checked (22003 past the anchor's type), where
  PostgreSQL refuses it: datascope's walks (`SELECT 37 UNION ALL SELECT parent_id ...`)
  rely on it.
- ntile read its bucket count on every row; PostgreSQL's is the partition's first row's.
- RANGE frames over float infinities: an infinite offset against an infinite key made NaN,
  no rows (PostgreSQL: every row); a NaN offset was taken (22013).
- A numeric RANGE offset past numeric's range was 22003; it is "every row on that side".
- GROUPS without ORDER BY was taken (42P20).
- Variances of no spread printed `0.00000000000000000000`; PostgreSQL's `0`.

Open:

- A sliding frame whose start moves rebuilds its aggregate each row: O(n^2) (50000 rows:
  10 s, PostgreSQL 0.04 s with inverse transitions).
- A frame offset reading an outer query's column is 42P01 (bound without the outer scope).
- Not implemented, clean errors: RANGE with an interval offset over dates and timestamps,
  GROUP BY in a recursive term, a forward reference between CTEs of WITH RECURSIVE,
  SEARCH/CYCLE, WITH ... INSERT ... RETURNING.
- SQLSTATEs that differ: ORDER BY of a set operation by a non-output name (0A000, PG
  42703/42P01), RANGE over text (42883, PG 0A000), `rank(v) over ()` (42883, PG 42809), an
  int key with a numeric offset taken (PG 0A000), `ORDER BY x, x` with a RANGE offset
  refused (PG takes it).

## Q-R12. The JIT against the interpreter (2026-12-09)

Differential, MEMORIA_SQL_JIT on/off/auto against PostgreSQL: about 25000 random statements
(int2/int4/int8 extremes and NULLs through + - * / %, casts, CASE, coalesce, nullif, BETWEEN
SYMMETRIC, IN, IS DISTINCT FROM; PREPARE/EXECUTE; joins, LATERAL, correlated subqueries,
windows, set operations), prepared statements across DDL and ROLLBACK, wide tables with
dropped columns and large values, clustered tables. The JIT and the interpreter never
disagreed. Fixed (tests/sql/slt/review_q12.test, both modes):

- JIT compile time grew faster than a fragment's size (5000 expressions: 9.7 s; 20000:
  245 s and 1 GB), the JIT's process-wide lock held throughout, every other database's
  compile and code removal waiting. A fragment of more than 1000 expression nodes runs
  interpreted (5000 expressions: 0.17 s).
- A strict function returned NULL at its first NULL argument, unevaluated arguments' errors
  hidden (`x + y*2` with x NULL and y*2 overflowing: NULL; PostgreSQL 22003). Every argument
  is evaluated first, in eval and in the JIT's strict().
- A simple query reading `$n` (no values come with it) read NULL: 42P02 "there is no
  parameter $n" (Database::exec, msql, msqld's Query, the slt runner; Statement::
  require_no_params).
- An EXECUTE argument out of its parameter's range was 42804 "cannot be coerced": 22003.

Open (both modes, not the JIT's):

- A subquery's or CTE's columns are computed before the outer WHERE: `select id, y from
  (select id, c+1 as y from t) s where id = 2` overflows on a row PostgreSQL filters out
  (no predicate push-down; the largest class of differences in the random runs).
- No constant folding: `y*2 + null::int4` raises where PostgreSQL's folded NULL does not;
  a constant overflow with no rows does not raise where PostgreSQL's does.
- `x IS [NOT] UNKNOWN` does not parse.

## Q-R13. Values' input, output and casts (2026-12-09)

Differential against PostgreSQL 19 (TimeZone UTC, DateStyle ISO, MDY): about 5900 generated
and 700 hand cases. Clean: integer input, casts and overflow; float to integer rounding;
assignment casts; numeric + - / % within 38 digits; typmod rounding; date and timestamp
arithmetic, age, justify_*, extract, date_trunc. Fixed (tests/sql/slt/review_q13.test):

- `round`/`trunc(numeric, s)` with s at or below -38: a SIGFPE (10^|s| overflowed to 0; the
  loop ran 2^31 times for the least s), garbage of the wrong sign, `2*rem` overflowing near
  10^38, a 39-digit result taken; and a negative scale rounded twice (to an integer
  first: `round(14.5, -1)` was 20). Rounded once from the value's digits; 0 past them;
  22003 past 38 digits.
- Interval input: SQL's `Y-M` and `D H:M:S` forms were numbers of seconds (`'1-2'` was
  `-00:00:01`, `'1 2:03'` was `02:03:01`); two bare numbers were taken (`'1 2'`).
- A bare `bpchar` was `char(1)` (`'hello world'::bpchar` was `h`); it is of no length.
- Numeric power's scale was 16 digits after the point always (0.1^20 was 0, 10^25 had a
  fraction); PostgreSQL's power_var/power_var_int scale by the result's weight.
- A numeric literal numeric does not hold became a float8 even when that lost its digits
  (`12345678901234567890.1234567890123456789` stored as 12345678901234600000): a float8
  only when its shortest text has the literal's digits (3.4028235e38, 1.17549435e-38,
  1.7976931348623157e308), else 22003. Review Q-R6's expected scales of an integer power
  (`3::numeric ^ 40` with 16 zeros after the point) were wrong: PostgreSQL 18 and 19
  print `12157665459056928801`; corrected.
- A product or quotient with all its digits past the 38th after the point was 0: 22003.
- Zone displacements past 15 hours or 59 minutes were taken (22009); a two-digit year was
  year 24 (`'24-01-01'`, PostgreSQL's MDY reading differs): 22008.
- float4 input and numeric to float4 were rounded twice, through double.
- The date range's upper end was inclusive (`'5874898-01-01'`, `date '5874897-12-31' + 1`);
  make_date and to_timestamp took a day/second before julian day 0.
- `extract(quarter from` a negative interval`)` was positive; `int2 << n` took the count
  modulo 16, not C's int's 32.

Open:

- `SET TimeZone` takes any zone and SHOW reports it, while every value stays UTC
  (UTC-only is documented; drivers send their zone at startup, so refusing it is a design
  question).
- char(n): (LIKE and regular expressions fixed in Q-R22) `char = varchar` compares
  differently; the common type of char/varchar/text is always text (PostgreSQL keeps the
  first: `'a'::char(3) union select 'a  '::text` is one row there); char(n) to bytea drops
  the padding.
- Numeric division whose quotient has few digits left at scale 38 keeps them (8 significant
  digits where PostgreSQL has 19); stddev(numeric) has 15 digits; ln near 1 loses digits
  to binary128 cancellation.
- Sub-microsecond halves in interval input round half-even on the digits; float8 output is
  shortest round-trip where PostgreSQL's Ryu output is sometimes longer (same value).
- Lenient input: `'1 day 1 day'`, `'1 hour ago ago'`, `'1days2hours'`, `'+-1'::int`,
  `'\X41'::bytea`, `decode('YWJ','base64')`, `varchar(0)`.

## Q-R14. Indexes and the planner (2026-12-09)

Differential, with indexes, without them, and PostgreSQL 19: about 125000 random queries
(int2/4/8, text, varchar, char(n), numeric, date, timestamp, float8 columns with NULLs,
duplicates and extremes; 1-5 single and multi-column indexes, clustered keys; every
comparison, BETWEEN, IN, = ANY, IS NULL, NOT, OR, constants of other types; joins, LATERAL,
correlated subqueries, DML with a dump after each), and by hand: interval, timestamptz,
bytea, boolean, real keys, infinities, NaN, -0, 40000-row indexes with 600-byte keys, ALTER
on indexed tables, DROP rolled back, TRUNCATE, REINDEX, reopen after CHECKPOINT/VACUUM,
prepared statements across CREATE/DROP INDEX. An index never changed a result. Fixed
(tests/sql/slt/review_q14.test):

- An outer join's ON reading a FROM item before the join (`from a, b left join c on ...
  a.x`) crashed or gave wrong rows (the column's slot shifted below the join's): 42P01
  "invalid reference to FROM-clause entry", as PostgreSQL, for inner joins too.
- CASE, COALESCE, GREATEST, ARRAY[] and VALUES cast untyped literals to the first typed
  value's typmod (`coalesce(null::varchar(1), 'abc')` was 'a'; `'a' = any(array['ab'::
  char(2), 'a b'])` true): a typmod only when every input has it.

Open:

- char(n) against varchar and text (with Q-R13's): `varchar = char(n)` compares as text
  (PostgreSQL's as bpchar: trailing spaces ignored); an IN list of char(n) and text resolves
  to text (PostgreSQL's bpchar).
- `= ANY(array)`, IS NULL and ORDER BY ... LIMIT do not use an index; an int2 column against
  an int4 constant neither (the column is cast).
- Taken where PostgreSQL refuses: `BETWEEN 'a' COLLATE "C" AND 'b'`, FULL JOIN on a
  non-equality, DROP COLUMN and TRUNCATE under an open cursor (the cursor keeps its rows).
  Not parsed: BETWEEN ASYMMETRIC, NULLS NOT DISTINCT, an alias in UPDATE/DELETE. `DROP INDEX
  t_pkey` says "does not exist" (PostgreSQL: the constraint needs it).

## Q-R15. Save, load, damaged files (2026-12-09)

Held: kill -9 at any point of a save left the old or the new state; the save's order (write,
fsync, rename, fsync the directory); tables, indexes, views, defaults, CHECKs, dropped
columns, schemas and pg_class OIDs identical after a reopen; a read-only session does not
rewrite the file; an empty file, text, SQLite, a directory, /dev/null, a FIFO, an unreadable
file, a bare header: clean errors. Fixed (tests/unit/sql_test.cpp "a damaged database file
is refused", core_errors_test.cpp "a file stream's buffered tail"):

- A write failing at the end of a save (EFBIG, ENOSPC while the stream's buffer was flushed
  at close) was success: CHECKPOINT and close returned 0, a truncated file replaced the
  database, the next open crashed. `FileOutputStreamHandlerImpl::close` and `flush` record
  the failure.
- The image had no checksum (its "Checksum" record counts records): 1488 of 2500 bit flips
  opened with other values, 77 crashed (deserializers overrunning the heap), counts read
  from the file allocated without bound (67 GB), 49 of 64 truncations crashed (a short read
  left the block buffer unwritten). The image file is sealed with a CRC-32C trailer and
  verified before it is parsed (docs/memory-store-image.md: byte 7 of the signature 2,
  unsealed images of before load unverified); a short read fails the stream; the loader's
  counts are checked against a failed stream. 400 random bit flips: 400 refused.
- Two processes saving one file wrote one temporary file (a fixed name, O_TRUNC): after the
  first rename the second wrote into the live database, an unopenable mix. A save's own
  file (O_EXCL, pid and number), removed when the save fails.
- A save made the file 0666 less the umask (a 0600 database world-readable) and replaced a
  read-only one: its mode and owner are kept, a file we may not write is refused.
- A symbolic link was replaced by a file (the target never written), a link loop was a new
  database; a relative path was resolved at each save, not at the open. The path is
  resolved at open (canonical, ELOOP an error).
- msql exited 0 when its last write failed: Database::close() returns the error, msql
  exits 1.

Open:

- A crafted file with a valid CRC is parsed by trusting deserializers; an unsealed file of
  before is loaded unverified.
- No file lock: two processes' sessions still lose each other's updates (Q-R10).

## Q-R16: msqld, concurrent sessions (2026-12-09)

50 and 200 clients of mixed short transactions for a minute lost and duplicated no rows; a
reader outside a writer's transaction never saw uncommitted rows; a dropped owner's
transaction rolled back at once. Fixed (tests/msqld/msqld_test.py `review_q16`,
`review_q16_shutdown`; tests/sql/slt/review_q16.test):

- A client pipelining a batch (100000 queries in one send) froze the server for its run:
  other sessions' lock waits did not time out (55P03 never came), SHOW and new connections
  waited 22 s. Its buffered messages ran without a fiber switch. A session yields between
  two messages.
- A prepared statement (SQL PREPARE, a protocol Parse) re-planned after DDL took the new
  columns: rows of 2 columns under a description of 3, a client decoding text as int. One
  whose result's types change fails with 0A000 "cached plan must not change result type",
  as PostgreSQL's, until prepared again (`Statement::fix_result_shape`; a library
  Statement is re-planned to the new columns, as before).
- An in-memory database slowed with every statement, read-only ones too (`select 1` 0.07 ms
  → 6 ms after 500000): a statement's dropped snapshot stayed in the store's history until
  a save packed it. The storage packs the history every 64 statements.
- A checkpoint never ran under steady load (a file not written for the whole of a load):
  the timer's tick skipped a busy database. A checkpoint due is written when a transaction
  releases the database.
- At SIGTERM a statement waiting for the lock ran and was written after its connection was
  closed: the stop was checked only while the lock was held by another. Checked after the
  wait too.
- lock_timeout '0.3s' was the 30 s default, '1500us' 1.5 s: PostgreSQL's units and
  fractions.
- Sessions got a bare EOF at shutdown: an idle or waiting session gets FATAL 57P01.

Open:

- A running statement is not cancelled (CancelRequest, statement_timeout accepted and
  ignored) and stalls every session for its run: the engine does not yield inside a
  statement.
- A transaction aborted by an error (25P02) keeps the database until its ROLLBACK
  (PostgreSQL releases its locks at the error).
- TEMP tables are the database's, seen and kept by every session (F30).
- pg_cancel_backend, pg_terminate_backend, pg_backend_pid, pg_sleep do not exist.

## Q-R17: container cursors, chunks and rides under mutation (2026-12-09)

Differential walks with mutations interleaved (Vector<Varchar>, Multimap, Map at every leaf
boundary ±1, keys of the largest length) and copy-on-write isolation of a parent's cursors
(memory store, SWMR with 20 commits and a small cache) found nothing. Fixed
(tests/unit/ctr_review_test.cpp):

- `next(n)` from before the start skipped the first entry (Map, Vector, Set, Multimap keys and
  values): the first step is to the first entry, the mirror of `prev()` from after the end.
- A multimap values chunk's `prev_chunk()` at a part's start was the chunk itself: a backward
  walk never ended. It is the previous part of the run, at its start; none from the first.
- A values chunk's `chunk_offset()` was 0: it is the part's offset in the run
  (`entry_offset() == chunk_offset() + entry_offset_in_chunk()`).
- `MultimapValuesChunk::my_key()` was a stub returning null: removed from the API.
- A handle of a container dropped in its snapshot dereferenced a null root (memory store) or
  reported a damaged node (SWMR): NOT_FOUND, "Container ... has been dropped".
- `Vector::insert(at > size)` appended: INVALID_ARGUMENT, as `set()` and `remove()`.
- `next(n)` with n near 2^64 wrapped into an intermediate leaf: a count is bounded by 2^62.

Open:

- The borrow check sees a leaf changed in place only: in a snapshot branched from a committed
  one a write copies the leaf and a held cursor reads the old values silently (docs
  ctr-api-design.md, section on cursors, now says so).
- A cursor used after a mutation of its snapshot away from its leaf fails with internal
  assertions (`idx <= size()`, "Child ... is not found in its parent node"), none with NDEBUG;
  after `clear()` a memory store cursor reads the removed entries.
- A multimap keys chunk on a leaf of values only is `is_after_end()` mid-container
  (`next_chunk_with_entries()` passes such leaves).

## Q-R18: Writ values in containers, large documents (2026-12-09)

Hostile images (20000 mutated documents, 3000 mutated tuple keys) were refused or read, never
a crash; key differentials over Double (-0.0, NaN, ±inf), Real, Varchar and nested tuples,
documents of 0 B to 5 MB in a Multimap, big→small→big replacements, and SQL's 1 MB text,
bytea and arrays through a saved file found nothing. Fixed (tests/unit/writ_key_test.cpp
"review Q-R18"):

- A document holding a Real (a boxed f32, `to_writ<Real>`) was written and never read back
  ("misaligned ref"): Writ's `box_in<float>` aligns to 4, an image's objects are 8-aligned.
  `dt_make_f32` boxes 8-aligned; `writ_image()` checks a document taken as it is (one that
  fails is compactified and checked: INVALID_ARGUMENT if it still fails). Cost: a write of a
  document checks its image once, linear in its size, as a read does.
- `WritKey(Binary)` keys were ordered by the images' words (`[1] < [0,1]`, a set by length
  first): bytewise, then by length (`dt_compare`), at the top and inside tuples. A
  `Set<WritKey(Binary)>` of before is in the old order: its keys are to be inserted again.
- `WritKeyView::hash` of Interval keys equal by their span (1 mon, 30 days, 29 days 24h)
  differed: hashed by the span, a tuple's by its elements'.
- A Multimap document read in place did not borrow its leaf: an update of another key in the
  leaf shifted it under the document, a SIGSEGV. The document keeps the values' column, which
  borrows the leaf: MEMORIA_PKD_CHECKS panics at the shift, as for a Map.
- The headers and kb/structured-documents.md said "an update of its key changes it": a
  document read in place must not live through any change of its leaf (its key's update, an
  insert or removal in the leaf); they say so, and how to keep one (a copy).

Open:

- The panic names "a view handed out by an iterator", not the `writ_find` document.
- The memory store's `memory_stat()` is always 0 (its traversal commented out): the space of
  a large document replaced by a small one is not measured.

## Q-R19: pg_catalog, information_schema, drivers' metadata (2026-12-09)

Against PostgreSQL 19 on the same DDL: format_type and atttypmod of 25 types, pg_type's array
links, OIDs across sessions and restarts, DDL rolled back in the catalog, psql's `\d`, `\d+`,
`\di`, `\dt`, `\dn` agree. Fixed (tests/sql/slt/review_q19.test, tests/msqld/msqld_test.py
`review_q19`):

- A dropped column moved the later columns' attnums down (PostgreSQL keeps them, the slot
  `attisdropped`): pg_attribute, indkey, conkey, `ordinal_position` and RowDescription's
  column number changed, and pgjdbc, caching columns by (table, attnum), wrote an updatable
  ResultSet's value into another column. A column keeps its attnum from its making
  (`Column::attnum`, `Table::natts`, derived by replaying the table's CREATE and ALTERs: no
  change of the stored catalog); pg_attribute has the dropped slots' rows, relnatts counts
  them, the 1600 columns' limit too.
- An error of a re-planned statement whose result changed had no routine: pgjdbc and asyncpg
  re-prepare on `R RevalidateCachedQuery` only, and failed at every run after a DDL. msqld
  sends it.
- Catalog functions called a row at a time rebuilt the catalog's lists at each call: 2000
  tables' `attrelid = 'mt5'::regclass` 8.3 s, `pg_get_constraintdef` over 6000 constraints
  5.9 s, `pg_table_is_visible` over pg_class 1.8 s. The lists and hashes by OID and by name
  are cached for the catalog's version (`Storage::catalog_cache`): 3 to 15 ms.
- `to_regclass`, `to_regtype`, `to_regnamespace`, `to_regproc` (NULL for no object;
  psycopg's `TypeInfo.fetch` reads `to_regtype`), `quote_ident` (reserved words quoted).
- RowDescription's typmod was -1 for `timestamp(p)`, `time(p)`, `interval` and every array:
  the catalog's (`pg_typmod`).
- information_schema.columns had 12 of PostgreSQL's 44 columns (GORM's query read
  `numeric_precision_radix`): all, in its order; `schemata.schema_owner`; the views
  `check_constraints`, `constraint_column_usage`, `sequences` (empty).
- Defaults: `CURRENT_TIMESTAMP` was shown `current_timestamp()` (a syntax error); `DEFAULT NULL`
  was a default (`atthasdef`, `column_default 'NULL'`). `LOCALTIME` is had.
- `pg_relation_size('"a.b"')` and the other sizes took the text as the name: read as regclass.
- regclass and regtype input: blanks trimmed, a type's modifiers taken ('varchar(10)').
- `'2020-01-01 1:2:3.4567'::timestamp` was refused: a minute and a second of one digit.

Open:

- `regprocedure`, `'now'::regproc` (only the types' I/O functions are known).
- `ctid`, `xmin`, `pg_backend_pid()`, `pg_get_serial_sequence()`, pg_stat_activity,
  pg_stat_user_tables, pg_enum, pg_sequence, pg_depend, pg_tablespace.
- `indkey::text` is `{3,1}` (PostgreSQL's int2vector `3 1`); a dropped slot's atttypmod -1.
- `information_schema.routines`; an interval's `interval_type`.

## Q-R20: datascope over store introspection (2026-12-09)

About 1,000 damaged copies (bit flips, random bytes, 0xff runs) of SWMR Cow, CowLite, LMDB and
OLTP stores, through 22 queries: on the SWMR pair alone 293 (store, query) pairs crashed. Also a
tree with a cycle, point lookups over 133K nodes a snapshot, a live writer in another process,
the MCP server. Fixed (tools/datascope/tests/damaged_store_test.py, `datascope.damaged_store`):

- An inspection open validated nothing at load (ST5: "introspection validates what it shows"),
  but the containers' code that lists, sizes and reads the blocks (the directory's
  `container_names()`, `ctr_properties`, `allocation_map`, a container's size, the store's
  walks) trusts what it loads: a damaged node crashed it (SIGSEGV, SIGBUS, the `noexcept`
  `PackedMapSO` constructor's panic). An inspection validates each block it loads (SWMR, LMDB);
  one that fails is recorded and is CORRUPT_DATA to every read but those in an
  `InspectRawReads` scope (`core/container/store.hpp`): the node relations, which show it with
  its `validation`. A container whose root is corrupt does not open: its containers row has
  the error. Cost: a read-only snapshot's block resolve tests one flag (the store is an
  inspection) and, only when an inspection has recorded failures, one hash lookup.
- Node fields, dumps, edges, objects of a node that fails its validation were decoded
  (`node_events`): CORRUPT_DATA as the row's error (tests/unit/corrupt_store_test.cpp now
  expects it; the node row, its validation and its packed structures' are shown). The test's
  node is below the root (a Multimap of 60000 keys, three levels).
- A child that is an ancestor (a damaged branch) made `nodes`, `containers`' counts, `edges` and
  the `WITH RECURSIVE` walks over `parent_block_id` endless, memory growing: a walk visits a
  node once, takes a child only one level below its parent (else an error row, not a node to
  walk), and no more children than the node's block can hold IDs; the node index and the bound
  `parent_block_id` lookup likewise.
- A damaged Cow BlockMap node naming a non-BlockMap block recursed through `placement_of()`
  until the stack overflowed: a BlockMap lookup inside one is CORRUPT_DATA.
- A system container that did not load, or a directory that did not read, failed every
  query that lists the snapshot's containers: listed, its row has the error.
- 5 of the README's 20 queries failed (SQLite's `sum(bool)`, `coalesce(bigint, text)`, bare
  columns under GROUP BY, `offset` unquoted): all run.

Open:

- A store with local damage (one old superblock, the history root, a BlockMap header, a file
  truncated or not a multiple of 4096) does not open at all: an inspection open is the strict
  open; ST5's "superblocks and history readable" needs an open that keeps going.
- MCP `limit` bounds the rows sent, not the work: an endless recursive CTE runs until memory
  ends; `notifications/cancelled` is ignored. Needs a statement timeout or a row budget in the
  engine.
- Access patterns bound only by `=`: `parent_block_id IS NULL`, `IN`, `OR`, `= ANY` scan (the
  README says IS NULL binds the roots).
- `r.offset`: Logos' SQL grammar takes no reserved word after a dot (PostgreSQL does).
- `objects` lists packed slot rows no edge reaches.
- A user-container directory that does not read, without system containers listed, shows
  no containers and no error (checks has it).

## Q-R21: COPY (2026-12-11)

Against PostgreSQL 19 in a private cluster: about 100 SQL scripts through msql and psql,
95 inputs sent as CopyData of 1, 2 and 3 bytes, 24 FREEZE cases over SAVEPOINT, RELEASE,
ROLLBACK TO, TRUNCATE and CREATE. Reproduced and fixed (tests: msqld_test.py
`review_q21`, msql_remote_test.py `copy_review_as_postgresql`, sql_capi_test.cpp and
python_test.py's re-entry):

- A COPY waiting on its client in msqld broke the stack-depth check of every other
  session on the thread: the anchor (`StackAnchor`, thread-local) was the COPY's, a fiber
  stack apart from the other session's, which got 54001 at once (two runs in three) or no
  check at all. A call of a COPY's stream suspends the anchor (`StackSuspend`).
- A stream's callback that ran statements on its own connection (the C API, so every
  package) ran them inside the COPY: a DROP TABLE of the COPY's table crashed the process.
  The connection's calls inside its callback are 55000 "another command is already in
  progress" (libpq's words). In the C API, not the engine: msqld's sessions share one
  `Database`, and another session's SET or SHOW runs while a COPY waits.
- COPY BINARY (and binary protocol parameters) took what the types' recv functions refuse:
  text, json, jsonb, text[] not UTF-8 or with NUL, a name of 64 bytes or more, time out of
  0..24:00, an array of another element type (an int4 or text into an int4[] was cast),
  array flags other than 0 or 1. The errors are PostgreSQL's: too few bytes 08P01
  "insufficient data left in message", too many "incorrect binary data format" (in bind
  parameter N, improper binary format in array element N), numeric's "invalid
  digit/sign/scale/length in external "numeric" value", "unsupported jsonb version number
  N"; "in bind parameter" was said inside COPY too. An array's lower bound other than 1
  is 0A000 (arrays start at 1 here; PostgreSQL keeps `[5:5]={7}`).
- A quoted name in an option's value kept its quotes: `FORCE_QUOTE ("A")` was column
  `"a"`, `FORMAT "csv"` the format `"csv"`.
- A FORCE option's column named twice was taken; 42701 "column specified more than
  once", the list checked before its columns' membership (CopyGetAttnums).
- msql ran a failed COPY FROM STDIN's data as SQL: `\.` was an invalid command and the
  statement after it was lost (a ROLLBACK after a failed COPY left the script in an
  aborted transaction). psql skips the data to `\.`; msql too. A COPY's messages are at
  the line of its data's end, as psql's; a COPY TO STDOUT that wrote nothing printed its
  tag; `\copy`'s file errors are psql's client errors (`error: PATH: strerror`, a
  directory refused; it was COPY 0).
- A prepared COPY TO kept the columns of its Parse after ALTER TABLE (2 of 3 columns,
  or 42703 after a DROP COLUMN): it is rebound when the catalog changed, before its
  CopyOutResponse counts the columns.
- `COPY (SELECT $1) TO STDOUT` printed `\N`: 42P02 "there is no parameter $1" at it.
- COPY FROM's WHERE took a subquery: 0A000 "cannot use subquery in COPY FROM WHERE
  condition"; aggregates', window functions' and set-returning functions' errors name
  "COPY FROM WHERE conditions".
- `\.` at the data's end without its newline ended the data: "end-of-copy marker is not
  alone on its line" (the next character is '\0' at the end, as CopyReadLineText's).
- ON_ERROR set_null counted columns ("in 3 rows" for two); a row once, and LOG_VERBOSITY
  verbose gives each column's NOTICE.
- An invalid UTF-8 sequence at a line's end named its bytes without the newline PostgreSQL
  shows (`0xe2 0x82 0x0a`).
- A message other than COPY's inside CopyIn: msqld sent the ERROR and ReadyForQuery and
  went on; PostgreSQL's error is raised with the message unread, so the error recovery's
  FATAL "terminating connection because protocol synchronization was lost" follows and the
  connection ends. A FATAL ends the session: nothing goes out after it (a framing error's
  FATAL was followed by an ERROR and ReadyForQuery).

Fixed from the code:

- The server files' errors took 58030 for EROFS, EPERM, EISDIR, ENOTDIR:
  errcode_for_file_access's states (42501, 42809, 53100, ...).

Not reproduced (kept as the reviewer's checks): mixed newlines, `\.` mid-line and quoted,
escapes, CSV quotes across chunks, HEADER MATCH, FORCE_NULL and FORCE_NOT_NULL, DEFAULT,
ON_ERROR ignore and REJECT_LIMIT, about 60 option errors, CONTEXT's 100-byte cut, binary
header and field errors, COPY TO's quoting in text, CSV and json, a failed COPY's rows
(none kept), constraint errors, index consistency after ROLLBACK TO, CopyFail, Sync and
Flush inside a COPY, a connection dropped mid-COPY (its locks released).

Open:

- COPY TO runs its query to the end before the first CopyData (`execute_run`): its memory
  and first row's latency are the result's size, not a row's.
- (Fixed in Q-R22: an IN's, ANY's and LIKE's errors are at the operator.)
- Engine gaps the scripts met, not COPY's: data-modifying WITH, `random()`, tables of no
  columns, foreign keys, generated columns, ENCODING other than UTF8.

## Q-R22: regular expressions (2026-12-11)

Against PostgreSQL 19 (`--locale=C`, UTF8): about 16,000 random ARE patterns over every
regexp function and flag, 5,000 SIMILAR TO and 4,000 LIKE statements, embedded and
through msqld. The ported engine and the regexp functions differed in nothing, their
errors included; every difference was LIKE's, char(n)'s or the binder's. Reproduced and
fixed (tests/pgdiff/inputs/review_q22.sql; the reviewer's 9,000 fuzz statements equal):

- LIKE was not PostgreSQL's MatchText. A pattern whose match reaches a trailing escape
  is 22025 "LIKE pattern must not end with escape character" (it matched the escape as a
  literal); `ESCAPE '%'` made no '%' literal (the wildcard was tested first); ILIKE folded
  the pattern before reading its escape (`ESCAPE 'X'` lost, `ESCAPE 'x'` taken from an
  `X`); a multibyte escape was "invalid escape string" (a byte count). The escape is
  read from the pattern as written, one character of any width; ILIKE folds the compared
  characters only. The escape's error has PostgreSQL's HINT; like_escape is strict (a
  NULL pattern with a bad escape is NULL).
- char(n) lost its padding under LIKE, ILIKE, `~` and SIMILAR TO: bpcharlike and
  bpcharregexeq match the padded value (`'abc'::char(5) like 'abc'` f, `~ ' $'` t), the
  pattern as text.
- `substring(text, unknown, int)` took the regex form and failed (42883): it is the
  positional one when the third argument is not text.
- `x ~ ANY (array)`, `~*`, `!~`, `!~*`, `~~` and its kin, `[NOT] LIKE | ILIKE ANY | ALL
  (array)` did not parse or bind: they do (PostgreSQL's subquery_Op over an array).
  A non-boolean operator's is "op ANY/ALL (array) requires operator to yield boolean".
- The errors of IN (subquery), op ANY/ALL and LIKE were at the left operand: at the
  operator, as gram.y's @2 (closes Q-R21's open position). `NOT LIKE`'s missing operator
  is `!~~`.
- regexp_split_to_table's "global" error named regexp_split_to_array.

Not reproduced (kept as the reviewer's fuzz): the regex engine's patterns, flags and
errors, regexp_replace's references, regexp_instr's and regexp_substr's arguments on
multibyte text, SRFs WITH ORDINALITY and LATERAL, per-row patterns, PREPARE, jsonpath's
like_regex; 100,000 levels of nesting are "too complex", `(a*)*b` on 1 MB and 1 MB patterns
stay bounded; statement_timeout cancels a backtracking match (57014).

Open:

- `op ANY/ALL (subquery)` for the match operators (the array form only).
- bigint arguments of the regexp functions are taken (PostgreSQL: no such function).
- `bytea LIKE bytea` (no operator).
- A constant's error (an invalid pattern) is not raised when no row is evaluated:
  PostgreSQL folds constants at plan time.

## Q-R23: json and jsonb (2026-12-11)

Against PostgreSQL 19 (`--locale=C`, UTF8): about 1,000 targeted statements and 4,400
random documents through every operator and function, embedded and through msqld
(text and binary). Reproduced and fixed (tests/pgdiff/inputs/review_q23.sql; the
restart in tests/msqld/msqld_test.py):

- A stored jsonb with a number was unreadable in a new process: the Writ numeric
  datatype was registered by jsonb's input only. A fresh msql or a restarted msqld
  printed the values empty, failed `->` with "a datatype that is not registered",
  compared every value equal (ORDER BY, DISTINCT, a unique index refused) and built an
  index of empty keys (`WHERE j = ...` found nothing). The datatype is registered by
  Database::open and by every reader (root_of).
- json_agg, jsonb_agg and json_object_agg with DISTINCT compared the arguments' JSON
  texts, unsorted: `1` and `1.0`, `0` and `-0` were two. They compare and sort the
  arguments, as PostgreSQL's; DISTINCT of json (and an aggregate's ORDER BY of json)
  is "could not identify an equality (ordering) operator", at the argument;
  `json_agg('a')` is "could not determine polymorphic type".
- json_typeof, json_array_length, json_array_elements, IS JSON (without UNIQUE KEYS),
  JSON(), JSON_SERIALIZE and FORMAT JSON's input resolved the strings' escapes and
  refused `\u0000` and lone surrogates: they do not (PostgreSQL's need_escapes).
- jsonb nested past 4096 levels was XX000 "writ::too_deep": 54001 "stack depth limit
  exceeded" (the limit is the Writ document's; PostgreSQL's is its stack's, 20,000
  levels are 54001 there too).
- A top-level scalar's `-> 0` and `-> -1` were NULL: the scalar (PostgreSQL's raw
  scalar is a one-element array; `#>` stays NULL).
- `json ? 'a'` (and `?|`, `?&`, `@>`, `<@`, `-`, `#-`, `@?`, `@@` with a json) cast the
  literal to json: "operator does not exist: json ? unknown".
- CASE and COALESCE of json and jsonb: "CASE/WHEN could not convert type json to jsonb",
  and CASE's common type takes the ELSE first (transformCaseExpr), which changes the
  order of "CASE types text and integer cannot be matched"; the errors are at the
  element (unify's positions).
- json_object(keys, '{}'): "wrong number of array subscripts".
- `E'\v'` was `v`: a vertical tab (PostgreSQL 16's escape).
- `type 'literal'`'s and CAST('literal' AS type)'s input errors were at the type's
  name: at the literal.

Not reproduced (kept as the reviewer's tests): json and jsonb input with every escape,
surrogate pair and number form, their errors' DETAIL and CONTEXT; jsonb's canonical
output and key order, jsonb_pretty; every operator with negative and out-of-range
indexes, containment of scalars and nested values; jsonb's order across types and
equality of `1` and `1.0` in GROUP BY, DISTINCT, set operations, hash joins, btree
indexes and upserts; jsonb_set, jsonb_set_lax, jsonb_insert, jsonb_strip_nulls; the
SRFs and their errors; the build and SQL/JSON constructors; casts of jsonb scalars;
binary send and receive of jsonb; 3 MB strings, 1M-element arrays, 100k-key objects.
PostgreSQL 19's `json_serialize(jsonb)` returns jsonb's binary image (`\x01`); ours
the text.

Open:

- json is accepted to 6,400 levels, jsonb to 4,096 (PostgreSQL: its stack's limit,
  about 12,800 levels of json); the 54001's DETAIL says so, PostgreSQL's HINT names
  max_stack_depth.
- `'x'::jsonb['0']` (a subscript in a type's name) is accepted, PostgreSQL's a syntax
  error.
- The binary parameters' errors have no CONTEXT "unnamed portal parameter $1".
- Not implemented (refused): json_populate_record(set), json_to_record(set), jsonb
  subscript assignment, multidimensional arrays, format(), DateStyle and IntervalStyle
  in to_json, jsonb_hash and jsonb_cmp, `(srf()).*`.

## Q-R24: jsonpath and the SQL/JSON query functions (2026-12-11)

Against PostgreSQL 19: its regression files through pgdiff (jsonpath.sql 259 of 259
units equal, jsonb_jsonpath.sql 915 of 918; sqljson_queryfuncs.sql and
sqljson_jsontable.sql differ in domains, CREATE TYPE, EXPLAIN and view texts) and about
900 targeted statements. Reproduced and fixed (tests/pgdiff/inputs/review_q24.sql):

- RETURNING text-like types read freed memory: JSON_VALUE, JSON_QUERY and JSON_TABLE's
  columns RETURNING varchar, bpchar or name without a length returned the input of a
  freed temporary (valgrind: Rows::Batch::intern); the text is kept in the pool.
- RETURNING bytea took the text's bytes: bytea's input (`"\\x4142"` is `\x4142`, an
  odd digit count an error).
- JSON_EXISTS, JSON_VALUE, JSON_QUERY and JSON_TABLE ran their paths without time zone
  usage (PostgreSQL's useTz): `.timestamp_tz()` of a date and datetime comparisons
  across zones failed.
- int2, int4 and int8 input took no `0x`, `0o`, `0b` or `_` (PostgreSQL 16's): taken,
  in `::int`, COPY, jsonpath's `.integer()` and `.bigint()`, RETURNING int; `'+-1'` was
  -1, an error. Plain decimals take the former from_chars path.
- time input took a date alone (`'2017-03-10'::time` 00:00:00) and a date with `T`:
  invalid input.
- `'[1]' @? '$.a'` was "operator is not unique", `'[1]' @? '$.a'::jsonpath` and
  `unknown @@ jsonpath` parsed the left side as jsonpath: jsonb's operators.
- PASSING the same name twice took the last value: the first.
- JSON_TABLE's columns named ordinality, exists or without were syntax errors (ColId).
- JSON_EXISTS took RETURNING: a syntax error, as PostgreSQL 17's.
- An infinite timestamptz datetime item printed "infinity+00:00".
- DEFAULT ... ON EMPTY | ERROR: an int4 DEFAULT of a boolean (and the converse) is cast;
  a number or a boolean to jsonb is "cannot cast behavior expression"; a column, a
  parameter, a cast of a column or an ARRAY[] alone is "can only specify a constant,
  non-aggregate function, or operator expression for DEFAULT"; an SRF "must not
  return a set".
- "expected JSON array" is 22P02, JSON_TABLE's column count 42P10.
- `.datetime("")` is "datetime format is not dated and not timed" (an empty format
  parses nothing, do_to_timestamp's).
- FORMAT JSON ENCODING UTF16 | UTF32 of a bytea input was taken as UTF8: "invalid source
  encoding name"; JSON_QUERY's RETURNING bytea ENCODING UTF16 is "unsupported JSON
  encoding".
- jsonpath had equality and an order: none, as PostgreSQL's (`=` "operator does not
  exist", DISTINCT, GROUP BY and ORDER BY "could not identify an ... operator").

Not reproduced (kept as the reviewer's corpus): jsonpath's numbers, escapes, variables,
keywords as keys, printing and precedence; strict and lax subscripts, arithmetic, the
item methods and their range errors; .** levels; like_regex; about 60 datetime
templates and every _tz case of jsonb_path_*; wrappers, quotes, EMPTY ARRAY | OBJECT,
numeric(p,s) and varchar(n) errors, PASSING of most types; JSON_TABLE's sibling and
nested NESTED PATHs with ordinality, ERROR ON ERROR, LATERAL with PASSING, views.
PostgreSQL 19's `json_query(jsonb '{}', 'strict $.a' default true on error)` is
`false` (a boolean DEFAULT to jsonb); ours "cannot cast behavior expression", as for
any other non-string.

Open:

- RETURNING a multidimensional array (Memoria's arrays have one dimension).
- `"char"` is char(1) here: RETURNING "char" of '12' is NULL, PostgreSQL's '1'.
- PASSING numeric or float NaN and Infinity are JSON strings, PostgreSQL's bare NaN.
- `DEFAULT $1` without parameters: "can only specify ..." before PostgreSQL's "there
  is no parameter $1".
- `unknown @@ unknown` is PostgreSQL's text search (not implemented).
- The errors of DISTINCT, GROUP BY and ORDER BY on a type without equality or order
  (json, jsonpath) have no position; PostgreSQL's are at the expression.
- `json_value(... default 1/0 on empty)` with a match: PostgreSQL folds the DEFAULT at
  plan time (division by zero), ours evaluates it when taken.

## Q-R25: GIN (2026-12-11)

A differential fuzz (a GIN table against an unindexed copy; jsonb_ops, jsonb_path_ops,
int[] and text[]; heap and clustered tables; inserts, updates of indexed, unindexed and
key columns, deletes, INSERT ... SELECT, rollbacks and savepoints, DROP and CREATE
INDEX; every operator and random jsonpaths): 37 seeds, about 14,000 predicates, no
difference, 8 more seeds queried in a fresh process on the store. Against PostgreSQL 19:
66 edge cases equal. Reproduced and fixed (tests/pgdiff/inputs/review_q25.sql; the
jsonpath's depth in tests/unit/sql_json_test.cpp):

- jsonb_ops refused a key or a string longer than about 1714 bytes (54000, a key
  longer than the container's largest), in INSERT and in CREATE INDEX over such a row.
  Such an entry is its 8-byte hash, the flag marked (make_text_key's JGINFLAG_HASHED),
  in the rows' entries and in `?`, `?|`, `?&`, `@>`, `@?` and `@@`'s; the rows are
  rechecked. PostgreSQL hashes past 125 bytes; here past 1717, the length no entry had
  before, so the indexes stored before are unchanged. array_ops's elements alike.
- The jsonpath parser overflowed the stack (2500 nested `!(`, 3000 parentheses, 20000
  minuses: a core dump, no index needed): bounded before the parse at 200 levels and
  4000 operators, 54001, as SQL's check_nesting (PostgreSQL takes 3000 parentheses).
- CREATE TABLE ... (LIKE t INCLUDING INDEXES | ALL) copied only the keys: the other
  indexes too, GIN with its opclass, named as CREATE INDEX names them.
- An opclass and USING's method were folded after unquoting: `"JSONB_OPS"` was
  jsonb_ops, `USING "gin"` was ""gin""; `pg_catalog.jsonb_path_ops` was a syntax error.
- pg_opclass's gin rows had their families' OIDs: PostgreSQL 19's (10066, 10092,
  10093), array_ops's opckeytype anyelement; pg_index.indclass has a GIN index's
  opclass.

Not reproduced (kept as the reviewer's fuzz and cases): empty containers, raw scalars,
`?` on nested values, `?|`/`?&` with `{}` and `{NULL}`, lax and strict jsonpaths,
numbers' forms, element types whose equality is looser than their bytes, COPY, UPSERT,
LATERAL operands, outer joins, 2000-key documents, DDL shifting columns and renames
with a reopen, binary parameters over msqld, two sessions, TRUNCATE, temp tables.

Open:

- The planner takes a GIN index whatever the selectivity (rows / 10): `j ? 'k'` of every
  row of 100k is 258 ms by the index, 50 ms by a scan (PostgreSQL scans).
- int2vector and oidvector (indkey, indclass, ...) are arrays: `{1,2}` subscripted from
  1, PostgreSQL's `1 2` from 0.
- A btree index's indclass is 0 (no btree opclasses in pg_opclass).
- A CREATE UNIQUE INDEX copied by LIKE is named as a key (c_n_key), PostgreSQL's c_n_idx.
- Array operators across element types (`int[] @> numeric[]`) are taken, PostgreSQL's
  not; jsonpath parameters in binary format are refused.


## Q-R26: msqld sessions, notifications, settings (2026-12-11)

Two to five clients against msqld and PostgreSQL 19: LISTEN/NOTIFY with clients that do
not read or close, the lock between sessions, pg_stat_activity, RESET and DISCARD,
temporary schemas, long names. Reproduced and fixed (tests/msqld/msqld_test.py
`review_q26`, tests/pgdiff/inputs/review_q26.sql):

- A listener that stopped reading and then closed aborted msqld (fibers/mutex.hpp:63):
  the notifying statement wrote the listener's notifications itself, on its own fiber,
  holding the listener's write mutex, and the session was destroyed under that write.
  A notification now only wakes the listener's notifier fiber (one at a time, posted);
  the session's end closes the socket and waits for it.
- The same listener stalled the notifier while it held the database: other sessions got
  55P03 and SIGTERM hung. The notifier no longer writes to another session's socket.
- LISTEN, UNLISTEN, NOTIFY in an extended batch ran outside its implicit transaction (a
  failing batch's NOTIFY delivered), and a Query's `NOTIFY c, 'd'; NOTIFY c, 'd'` was not
  folded: with other statements they are the batch's or the Query's transaction's.
- pg_stat_activity.query showed `COMMIT` (the implicit transaction's end) after a
  multi-statement Query or an extended batch: the client's text (the Query's, the
  Parse's), `Settings::set_client_query`.
- A session waiting for another's transaction showed `idle`: `active`, its query,
  wait_event_type `Lock` (wait_event `transactionid`).
- statement_timeout did not bound the wait for the database (only lock_timeout): the
  shorter of the two, 57014 "canceling statement due to statement timeout".
- A renamed ON COMMIT DELETE ROWS / DROP table lost its action (kept by its name): the
  actions follow the table's OID to its new name, at commit and after a rollback.
- DISCARD ALL kept the protocol's named statements and portals, and the settings: it
  drops them (the running portal apart) and runs RESET ALL with SET SESSION
  AUTHORIZATION DEFAULT, the changed parameters reported.
- RESET, SET ... TO DEFAULT and RESET ALL went to the built-in defaults, not the
  startup's (application_name, TimeZone, `options -c`): `Database::set_startup` keeps
  them as the session's reset values.
- current_schemas(true) left out pg_temp_N and printed a path's `pg_temp` as is: the
  temporary schema once made, first of the implicit ones unless the path names it.
- Names were not truncated: LISTEN took a 64-byte channel that NOTIFY refused. Every
  identifier is cut to 63 bytes at a character's start with PostgreSQL's NOTICE 42622.

Equal to PostgreSQL in the reviewer's other cases: a NOTIFY to oneself (CommandComplete,
NotificationResponse, ReadyForQuery), a rolled-back transaction's LISTEN, a notification
held until the listener's transaction ends, the cancel of a running statement.

Costs: a Query and an Execute copy their text into the session's entry (one string; the
statement's own text was already copied for each statement run).

Open:

- A listener that never reads keeps its notifications in memory without a bound
  (PostgreSQL's queue is 8 GB, then "too many notifications in the NOTIFY queue").
- statement_timeout's wait and the run after it are bounded apart (PostgreSQL: one
  timer from the statement's start).
- A named statement whose result type changed fails at Execute (0A000 "cached plan must
  not change result type"); PostgreSQL's fails at Bind.
- The identifier NOTICE is given at each run of a prepared statement (PostgreSQL's at
  its parse).
- Low: DROP of another session's pg_temp_M table is allowed; pg_listening_channels
  inside a transaction shows the committed channels; DROP TABLE with an open cursor
  over it is allowed (PostgreSQL's 55006); a view's `SELECT *` is expanded when read.
- Not implemented: pg_cancel_backend, pg_terminate_backend, SELECT INTO, serial and
  GENERATED columns, temporary sequences, ALTER TABLE ... SET SCHEMA.

## Q-R27: settings (2026-12-12)

About 470 cases against PostgreSQL 19: about 410 differential SQL cases (SET, SET LOCAL,
RESET, set_config, current_setting, search_path, units, enums, transactions and
savepoints) and about 60 wire and multi-session ones (ParameterStatus, extended batches,
settings beside another session's transaction). msqld never crashed. Reproduced and fixed
(tests/pgdiff/inputs/review_q27.sql, tests/msqld/msqld_test.py `review_q27`):

- One session's SET LOCAL changed another's settings: run beside a transaction, it went to
  the engine's SET LOCAL bookkeeping, which the holder of the transaction put back at its
  COMMIT. The holder took the other's work_mem, search_path, even its
  session_authorization (`session_user` changed). The bookkeeping is the session's own
  (`Database::Settings::local_saved`, `local_search_path`), and a SET LOCAL beside another
  session's transaction warns 25P01 and keeps nothing.
- ROLLBACK TO did not restore SET LOCAL's bookkeeping: `SET LOCAL x; SAVEPOINT s; SET x;
  ROLLBACK TO s; COMMIT` kept the SET LOCAL's value for good. A savepoint keeps it.
- set_config(..., true) outside a transaction was put back inside its statement
  (`current_setting` in the same SELECT saw the old value); SET LOCAL in a Query of
  settings only warned and did nothing (PostgreSQL's implicit block keeps it to the
  Query's end); in an extended batch SET LOCAL did nothing (PostgreSQL's: a WARNING, kept
  to the Sync). A statement's own SET LOCALs end with it; a server opens the implicit block
  of a Query's or a batch's settings-only statements (`Database::set_implicit_block`).
- A SET in an extended batch stayed when the batch failed (the settings before the batch
  are put back), and a failed Query of settings only kept its SETs.
- ParameterStatus was sent only after SET and DISCARD: now after any change of a reported
  parameter (ROLLBACK, ROLLBACK TO, the end of SET LOCAL, set_config, an aborted
  transaction), before ReadyForQuery. A transaction's settings go back when it aborts
  (to its BEGIN's or its innermost savepoint's), not at its ROLLBACK.
- set_config('search_path', '', false) was RESET; set_config's search_path did not fold
  unquoted names and took `a b`, `"a`, `a,,b`: PostgreSQL's SplitIdentifierString, 22023
  with "List syntax is invalid.".
- Integers, reals and enums took any text (statement_timeout 'abc', -1, '1 sec';
  extra_float_digits -1000 printed pi() as 3; work_mem ''; plan_cache_mode 'bogus'): parsed
  as PostgreSQL's parse_int (strtol's forms, fractions, units after spaces, rounding),
  parse_real and enums, with its messages, ranges and hints; SHOW in the largest unit that
  divides the value (`1s`, `1500ms`, `1GB`), enums in their names (`debug2`, `warning`,
  `read committed`). lock_timeout 0 is no limit (it was the server's default).
- set_config with a NULL name is 22004, a NULL value the default, a NULL is_local false
  (all were NULL). `SET application_name = a, b` is 42601; RESET of a transaction's mode is
  0A000; application_name keeps 63 bytes, non-printable bytes as \xNN, with the truncation
  NOTICE.
- SHOW transaction_isolation in a transaction ignored default_transaction_isolation.
- current_schemas listed a schema the path names twice twice; `search_path = pg_temp, ...`
  created in the next schema, not the temporary one; CREATE in pg_catalog was allowed
  (42501 now).

Equal to PostgreSQL in the reviewer's other cases: SET/RESET/DEFAULT with startup values,
Boolean spellings, SET and ROLLBACK without savepoints, client_min_messages filtering,
TimeZone's forms, search_path's display and long paths, current_setting(name, true),
startup options, client_encoding spellings.

Costs: ReadyForQuery compares the 15 reported parameters with those the client was told,
read from the session's settings in place (no swap, no copies; strings made only for a
change). Probe: 20000 `SELECT 1` Queries over one connection, msqld under `perf record -e
instructions:u`: report_changes is 0.41% of the process's instructions, Session::run 25%,
about 880 of about 54,000 instructions per Query (1.6%). A first version (the settings
swapped in for db.reported()) cost about 40,000 per Query.

Open:

- SHOW search_path gives the list normalized, PostgreSQL's the text as set
  (`a,b`, `Foo`, `1.5`).
- SET session_authorization takes any name (no roles: PostgreSQL checks the role).
- Not implemented: custom parameters (`myapp.x`, set_config('app.user_id', ...)); SHOW ALL;
  SET SESSION AUTHORIZATION, SET ROLE, SET SCHEMA, SET NAMES, SET SEED, SET XML OPTION;
  about 30 parameters (transaction_timeout, idle_session_timeout, check_function_bodies,
  xmloption, default_tablespace, ...); UPDATE of pg_settings; pg_settings' units, ranges
  and enumvals; ABORT, COMMIT AND CHAIN, PREPARE TRANSACTION's 55000; START TRANSACTION's
  tag BEGIN; DateStyle, IntervalStyle, bytea_output and the lc_ parameters have one value.


## Q-R28: V7's types, records, ADTs, eqrel, choice, float sums (2026-12-11)

Against Soufflé 2.5 and PostgreSQL 19: about 60 hand-written Datalog programs over records
(nested, lists, nil, `_`, negation, aggregates, input facts with quoted symbols), ADTs
(enumerations, nested branches, input), eqrel (mutual recursion, negation, symbols, floats,
duplicate input) and choice-domain, each also through `--dbsp-check`; dldiff's seeds 200 to
900 (no difference); lists and trees 20,000 deep; float sums against Python's math.fsum
(20,000 values from subnormals to 1e300); about 250 SQL statements on records, row
constructors and composite I/O through pgdiff. Reproduced and fixed
(tests/pgdiff/inputs/review_q28.sql, tests/unit/datalog_test.cpp "records, review Q-R28" and
"float sums do not depend on the order"):

- `p(x), x = [_, 1]` (a pattern with `_` for a bound variable) was "'_' in a record that is
  made, not read": a bound variable's pattern with `_` is read.
- A quoted symbol in a record's or an ADT's text read the escaped quote as its end:
  `["q\"r", 5]` in a facts file was "not a number". Soufflé's backslash takes the next
  character. And the text the DBSP check carries between engines (`field_text`) wrote a
  symbol with `,` or `)` bare: `$S(x,y)` was "not a T"; its symbols are quoted.
- A list or a tree 20,000 deep overflowed the stack when written (`.output`) or read (facts):
  format_field and parse_record recursed once a level. Both loop over a stack of the
  records open (Soufflé takes them).
- An exact float sum was inf when a running sum of doubles overflowed: `1e308 + 9e307 -
  1e308` inf (exact 9e307), `1e308 + 1.7e308 - 1.7e308 - 1e308` inf (exact 0), the mean of
  1e308 and 1.7e308 inf (1.35e308). The partials are long doubles, split into doubles for
  the correctly rounded result (docs/sql-engine-design.md, 5.2.1).
- `row(1,2) = null`, `t1 = row(1,'x'::text)` (a whole row), a VALUES column of records
  compared with ROW(): "a row value is compared with a row value of as many items". A row
  constructor against another value compares records, as record_eq; against records of
  other shapes 42804 "cannot compare record types with different numbers of columns",
  "cannot compare dissimilar column types X and Y at record column N" (where both shapes
  are known).
- `(1,2) = (select 1, 2)` (ROWCOMPARE_SUBLINK) was refused: the row's items compared with
  the subquery's one row, any operator of the six; "subquery has too many/few columns";
  another operator is its first pair's (`~`: "operator does not exist: integer ~ integer").
  A scalar or ARRAY() subquery of two columns is "subquery must return only one column"
  (it was IN's "subquery has too many columns").
- CASE's column was always "case": PostgreSQL names it after its ELSE when that has a
  strong name (a column, a function, a cast of one, a row, a subquery's column).
- `create table t as select array[row(1,2)] a` stored a record[] column, and the store did
  not open again (`type "record[]" does not exist`; in the session, a later failure lost
  the table). A record or record[] column of a table, a temporary table or a view is 42P16
  "column "a" has pseudo-type record[]" (a record column's was 0A000 "not supported yet").

Equal to Soufflé in the reviewer's other programs: records in negations and aggregates,
nil patterns, wide records, record equality and inequality, ADT branches' order and
output, eqrel closures and their sizes, choice-domain sizes, float output, unsigned and
number sums' wrap. Not compared: programs that crash Soufflé itself (an aggregate over a
record pattern, `count : t($A(_))`: "variable not grounded"); mdatalog accepts what
Soufflé's type checker refuses (`nil = nil`, `<` and max of an enumeration, `$C` without
parentheses, mean of numbers). Equal to PostgreSQL: row comparisons with NULLs, IS [NOT]
NULL and IS DISTINCT FROM of rows, IN of rows, records' text output and quoting, ordering,
DISTINCT, GROUP BY and set operations of records, row_to_json and to_jsonb of records.

Costs: the float sums' instructions are unchanged (1.02 G for 200,000 sums and means in
100 groups, perf stat, before and after).

Open:

- A choice-domain relation's `.input` keeps one tuple a key; Soufflé loads every line of
  the file (its functional dependency is checked only for derived tuples).
- `row op ALL (subquery)` and `row op ANY (subquery)` other than `= ANY` and `<> ALL` (0A000).
- Table row types are not types: `row(...)::t1`, `'(5,x)'::t1`, a column of type t1,
  `UPDATE ... SET r.b`, `pg_typeof(t1)` (record); `row(t1.*)`, `(row(...)).*`.
- Records of other field types are compared where PostgreSQL refuses: a ROW() with an
  untyped literal against a whole row, CASE or UNION of rows of other types.
- `alter table t add column r record[]` is "type does not exist" (PostgreSQL's pseudo-type
  error); ALTER COLUMN TYPE is not parsed.
- A record literal in a program nests to 200 levels (the parse's bound, M-R13).


## Q-R29: the C API and the Python, Node and Java bindings (2026-12-11)

Adversarial programs against libmsql (C) and each package: a COPY stream's callback that
calls back into its statement, its connection or another connection (close, finalize,
copy_streams, bind, a nested COPY); sources and sinks that give odd chunks or raise;
a connection shared by threads; errors, notices and handles after a refusal. The
packages' PostgreSQL side (psycopg, node-postgres, pgjdbc) was the reference where one
exists. Reproduced and fixed (tests/capi/sql_capi_test.cpp, tests/bindings/python_test.py,
node_test.js, BindingTest.java):

- `msql_copy_streams` from the running statement's own stream replaced the callback
  being called: `std::bad_function_call`, an abort (or a freed closure). It is 55000 like
  the connection's other calls there.
- `msql_finalize` and `msql_close` refused there returned MSQL_ERROR, the code of a close
  whose file write failed and released the handle: a binding could not tell them apart.
  They are MSQL_MISUSE with 55000 on the handle, which stays (capi.h, the design's COPY
  paragraph).
- A call refused inside a step's own stream left its 55000 on the statement after the
  step succeeded: a successful step clears the statement's error.
- Python: `stmt.close()` (or `copy_streams`) inside its COPY's reader freed the streams'
  state under the running callback: a segfault. Refused, the state kept.
- Python: `Connection.close()` inside a COPY stream marked the connection closed, lost its
  handle (never closed) and said 58030: 55000, the connection open.
- Python: one connection used from threads crashed the process (the module lets go of
  the GIL in a step; two threads ran the engine at once, `shared_ptr` assertion). The
  connection's native calls take an RLock (docs/sql-capi-design.md, Threads).
- Python: a source's chunk that is not str or bytes went through `bytes()`: an int n sent
  n zero bytes (22021). A TypeError, the cause of 57014.
- Python: a notice handler's exception was raised after its statement had run (the
  caller saw an error, the transaction left open); psycopg's: logged, the result kept.
- Python: a stream's KeyboardInterrupt or SystemExit became an OperationalError (its
  cause): raised as itself.
- Node: a source's empty chunks recursed in the native reader, one frame each: 57014
  "Maximum call stack size exceeded" after some ten thousand. A loop.
- Node: `db.close()` inside a COPY source said 58030, dropped the handle and marked the
  database closed; the running statement's `close()` there dropped it unfinalized, and
  `bind()` there ignored the refused reset. 55000, everything kept.
- Java: a COPY run from another connection's COPY stream on the same thread removed the
  thread's COPY state when it ended: the outer stream's next upcall threw a
  NullPointerException and the JVM exited. The outer state is put back.
- Java: `Connection.close()` inside a stream closed the connection's statements, then the
  handle (58030, `isClosed()` true): the database is closed first, refused with 55000
  and nothing closed.
- Java: one connection used from threads killed the JVM (the same assertion), and its
  statements' IdentityHashMap set, torn, made `close()` throw
  ConcurrentModificationException. `Native.Db` holds a monitor its statements share
  around every native call; the set is concurrent.

Equal or as designed in the reviewer's other cases: a COPY inside another database's COPY
stream (C, Python, Node), a source or sink that throws (57014 with the cause; Java's
IOException as itself, pgjdbc's), `throw 42` and `throw null` in Node, a Java source that
reads past its buffer (57014, IndexOutOfBoundsException), invalid UTF-8 from a source
(22021), a JavaScript lone surrogate (U+FFFD, as Buffer.from), statements and columns
after the database's close (the engine lives on), `msql_prepare` with a length that cuts
a statement, a NUL in a bound text (22021), more declared types than parameters.

Not compared with pgdiff: the round's surface is the API, not SQL (no review_q29.sql).

Open:

- A write transaction begun on one thread and continued on another is refused by the
  store (its writer is that thread's): Python's non-autocommit connection shared by
  threads gets XX000 "can't be updated from this thread or fiber"; psycopg's runs.
- A statement's finalize is refused while any statement of its connection is in a stream
  (the C API cannot tell the running one cheaply); the bindings keep the handle.
- bindings.*, drivers.*, msqld.msql_remote and values.matrix fail in a worktree
  whose path makes PostgreSQL's socket path longer than 107 bytes; run.py with a short
  WORK directory passes (bindings and drivers checked so).


## Q-R30: F79–F84, LIKE, TABLE, defaults, datetime punctuation, COPY FREEZE (2026-12-11)

Three probe files against PostgreSQL 19 through pgdiff (124 units of CREATE TABLE LIKE,
TABLE name and defaults; 124 of dates', times' and intervals' texts; 93 of COPY FREEZE in
transactions and savepoints). Reproduced and fixed (tests/pgdiff/inputs/review_q30.sql):

- LIKE's unknown option (`including nothing`) was refused without its position: at the
  option's word, PostgreSQL's LINE and caret.
- LIKE ... INCLUDING INDEXES copied a CREATE UNIQUE INDEX as a UNIQUE constraint
  (`t12_b_key`, in pg_constraint): an index, named as CREATE INDEX names it (`t12_b_idx`).
- A typed constant default was converted at CREATE TABLE: `smallint default 100000` was
  refused there; PostgreSQL's fails at the insert. ALTER TABLE ADD COLUMN still converts
  it (PostgreSQL's missing value), on an empty table too.
- A NULL default of a cast was dropped before its type's check: `int default null::text`
  was taken (42804 in PostgreSQL).
- A default's type error said "expression" and had no hint: "default expression" and
  "You will need to rewrite or cast the expression." (the insert's message has the hint
  too).
- F81 took quotes, commas and parentheses as separators but not '@' and '_', nor '/' and
  '.' between a date's fields: '@2022-07-04', '2022_07_04', '2022/07/04', '2022.07.04',
  '2022#07#04' were refused. Undelimited YYYYMMDD and YYMMDD dates were refused.
  '2022:07:04' is 22008 (an hour's field), as PostgreSQL's.
- An interval's text took no punctuation: '(1 day)', '1 day,', '"1 day"', '1 day; 2 hours'
  were refused.
- COPY FREEZE into a CREATE TABLE AS's table in its transaction was refused (55000): the
  table is created in the subtransaction.
- COPY FREEZE with an open cursor was taken: 25000 "cannot perform COPY FREEZE because of
  prior transaction activity" (copyfrom.c's ready portals).

Equal to PostgreSQL in the reviewer's other cases: LIKE's column order between own
columns, `like s, like s` (42701), INCLUDING ALL EXCLUDING DEFAULTS, temporary sources,
LIKE of a later-altered source, TABLE in unions, CTEs, subqueries, EXISTS and INSERT,
defaults with typmods (numeric, varchar, char), dates, arrays, booleans, 1/0 (at the
insert), CHECK against a default, COPY's defaults, FREEZE after TRUNCATE, in savepoints
(created before the savepoint: 55000), FREEZE false, FREEZE with COPY TO (22023), into a
view.

Open:

- LIKE of a view, of a catalog table (pg_class); `WITH (fillfactor = ...)`;
  `TABLE s *`, `TABLE ONLY (s)`.
- ALTER TABLE ... ALTER COLUMN SET DEFAULT and TYPE are not parsed (FREEZE after a
  rewrite cannot be compared).
- Dates' and times' words and forms of DecodeDateTime: today, tomorrow, yesterday, now
  as a date, allballs after a date, month and day names ('July 4, 2022'), AM/PM, Julian
  days ('J2459765'), named and abbreviated zones (America/New_York, pst, GMT+5),
  '2022--07-04'; timetz and daterange are not types.


## Q-R31: the planner by query partitioning (2026-12-12)

Series 4's first round. The reviewer ran about 200,000 random queries against msqld with
and without indexes and against PostgreSQL 19. About 45,000 of them were TLP and NoREC
partitions, over WHERE, HAVING, JOIN ON and aggregates. Another 17,000 queries exercised
index nested loops, and about 400 cases were checked by hand. TLP, NoREC and aggregate
partitioning never disagreed. Fixed (7), with tests `review_q31.sql` and msqld's
`review_q31`:

- More than 64 FROM items or joins: the binder's sets of units were `uint64_t` masks, and a
  65th unit was undefined behaviour. The result was wrong counts and, run again, a SIGSEGV.
  The masks are a `UnitSet` of any size now.
- An outer reference inside a subquery above a LATERAL read the LATERAL's frame. For
  example, `(select la.x from lb, lateral (select lb.y) s)` gave lb.y. The effects were
  wrong values, false XX000 errors, garbage dates and a SIGSEGV. PK::lateral and PK::apply
  now hand rows to their consumers with the enclosing frame on top of the correlation stack.
- A chain of 2100 CTEs, plain, NOT MATERIALIZED or under EXPLAIN, overflowed the session's
  fiber stack and aborted msqld. Binding a query and binding a CTE now check the stack's
  depth (54001), not only expressions.
- nullif's result was labelled with its first argument's type but held the value promoted
  for `=`. `nullif(-1, 1.5)` was XX000, `nullif(3, 1.5) / 2` was 1, and nullif of a date
  and a timestamp gave a garbage date. Its type and value are now those of `=`'s left
  operand, as PostgreSQL's: numeric for (int, numeric). For a cross-type operator (the
  integers, float4 and float8, date and the timestamps) the first argument is returned
  unchanged.
- max and min keep the later of equal values, as numeric_larger does: `max` of 3 and 3.000
  is 3.000.
- sum(float8) of -0 alone is -0: the state starts at the first value.
- A constant other than an integer in ORDER BY, GROUP BY or DISTINCT ON was accepted.
  `order by 'x'`, `order by 1.0`, `true` and `null` are now 42601 "non-integer constant
  in ORDER BY".

Found by the full suite during the round, fixed too: msql's password prompt (`-W`, and a
server's request) turned the terminal's echo off after it printed the prompt, with
TCSAFLUSH. An answer typed at once was echoed and then discarded, and msql waited for
input (msqld.msql_remote failed under load). Echo now goes off before the prompt, as in
psql's simple_prompt, and is restored with TCSANOW.

Costs: none on a hot path. The unit sets are built once per FROM at bind time. The stack
check is one comparison per bound query.

Open:

- `h1 a, h2 b LEFT JOIN LATERAL (select a.id) s ON true` is 0A000: a LATERAL inside an
  outer join that refers to a FROM item outside the join. PostgreSQL takes it. It needs
  the join planned as a LATERAL unit of its own.
- Unique constraints are checked at the statement's end: `update t set u = u + 1` over
  1, 2, 3 succeeds. That is the SQL standard's behaviour and PostgreSQL's DEFERRABLE one;
  PostgreSQL's default checks each row (23505). A deviation, kept.
- `LEFT JOIN ... USING (k)`, with k a date on one side and a timestamp on the other,
  gives the left's date, not the common type: only a full join's USING columns are
  computed.
- Chained comparisons parse: `a <= b <> c` (PostgreSQL: 42601).
- A LIMIT or OFFSET correlated to an outer query is 42P01.
- Nesting limits are below PostgreSQL's (each a clean 54001): about 200 parentheses, 1307
  UNION ALL arms, fewer than 2000 joins, 1000 nested NOTs.
- Not implemented: expression indexes, an empty select list, `UPDATE ... FROM`,
  `DELETE ... USING`, `WITH ... DELETE ... RETURNING`, row comparisons with `> ANY`,
  `random()`, the `enable_*` settings (accepted, ignored).


## Q-R32: msqld's wire protocol (2026-12-12)

About 250 raw-protocol cases against msqld and PostgreSQL 19. They covered:

- startup, framing and the extended protocol's state machine;
- binary parameters and COPY;
- disconnects, cancels and timeouts;
- 500 sessions and notifications.

Fixed (7), tested by msqld's `review_q32` and `scram_and_tls`:

- **A second SSLRequest inside TLS segfaulted msqld before authentication.** The startup
  loop took the TLS stream for a TCP one. SSLRequest and GSSENCRequest are now taken once
  each, and neither after TLS, as in PostgreSQL's ProcessStartupPacket. Again, either is an
  unknown protocol: 0A000 "unsupported frontend protocol 1234.5679".
- **NegotiateProtocolVersion carried 0, not 0x30000 (3.0).** libpq 18 with
  `max_protocol_version=3.2` refused the connection: "server requested downgrade to pre-3.0
  protocol version".
- **A portal went on returning rows in an aborted transaction, started or finished.** The
  25P02 check is now made before every portal's Execute except a transaction's end.
- **A portal survived ROLLBACK TO and read a table whose CREATE was undone.** ROLLBACK TO,
  in a Query or a batch, now ends the session's other portals (34000 after).
  PostgreSQL ends only the portals of the undone subtransactions. Savepoints are not
  tracked per portal here, so this is stricter.
- **CHECKPOINT committed a Query's or a batch's implicit transaction in the middle.** An
  INSERT before a failing statement was kept. The engine defers a CHECKPOINT in a
  transaction to the transaction's end; msqld no longer ends the transaction first.
- **A resumed portal's CommandComplete counted the whole run.** It now counts that
  Execute's rows (`SELECT 7` after 3 suspended). A finished portal's CommandComplete is
  `SELECT 0`, not the first run's tag again.
- **Memory held after large messages.** One 100 MB Bind left about 300 MB per idle session,
  for three reasons, each fixed:
  - FrameBuffer never released its capacity. It now starts over once read to its end,
    and a buffer over 1 MB is freed.
  - The unnamed statement kept its bound values past Sync. Its bindings are now cleared
    at Sync, unless a portal runs it.
  - pg_stat_activity.query kept the whole text. It is now cut to 1023 bytes at a
    character's start, PostgreSQL's track_activity_query_size.

  Probe: 4 sessions, each with one 100 MB Bind: RSS 74 → 76 MB after the batches (was
  210 → 1407 MB).

Costs: none on a hot path. The 25P02 check is one comparison per Execute. FrameBuffer::feed
gains one comparison per read.

Open:

- **`SET lock_timeout` (or statement_timeout) does not bound the wait of a statement in the
  same Query:** `set lock_timeout='1s'; select 2` waits the old timeout, because the
  Query takes the lock before its first statement. The same holds for SET LOCAL in an
  extended batch whose later statement takes the lock: the SET LOCAL is lost. Both come
  from the database lock, which docs/msqld-parallelism-design.md (P1, P4) replaces.
- **Portals and DROP TABLE / TRUNCATE:** both run while a portal over the table is open,
  and the portal reads the dropped data (PostgreSQL: 55006). This was open for SQL
  cursors since Q-R26.
- **Lock-free portals:**
  - SET and SHOW portals survive Sync (PostgreSQL: 34000);
  - a SHOW portal ignores max_rows.
- **Bind's result-format codes:**
  - more than one code on a statement without rows is 08P01 (PostgreSQL takes it);
  - an invalid code is refused at Bind, PostgreSQL's at Describe or Execute.
- **Startup parameters are not checked as UTF-8:**
  - user names are not cut to 63 bytes;
  - a startup `session_authorization` overrides the authenticated user (with Q-R27's open
    item).
- **Parse:** an unknown type OID is taken (PostgreSQL: XX000); Close 'S' of an SQL
  PREPARE's name does nothing.
- **Aborted transactions:**
  - a Query in an aborted transaction sends RowDescription before its 25P02;
  - Parse and Bind there succeed.
- **VACUUM** in a transaction block is accepted (PostgreSQL: 25001).
- **Still open from Q-R9 and Q-R16** (the one thread; the parallelism design):
  - CancelRequest waits for a running statement;
  - a disconnected client's statement runs on;
  - no startup timeout;
  - a Parse holds the lock to Sync;
  - a slow COPY OUT reader blocks the others.
- **Not implemented:** protocol 3.2, `sslnegotiation=direct`, FunctionCall, pg_sleep. A
  large Query's text parses slowly: about 275 ns per byte, against PostgreSQL's 10.


## Q-R33: window functions and aggregates (2026-12-12)

The reviewer compared about 6,500 random window queries, 4,000 random aggregate queries
and 400 hand-written cases with PostgreSQL 19. The window queries varied the frame mode
(ROWS, RANGE, GROUPS), every bound kind, the partition, NULLS FIRST/LAST and the key
types. The aggregate queries covered DISTINCT, ORDER BY, FILTER, ROLLUP, CUBE and
grouping sets. Fixed (6), tested by `review_q33.sql`:

- **Variance of bigint values overflowed silently.** var_pop, var_samp, stddev and
  variance of values near 2^63 were 0, or an arbitrary wrong number. The sum of squares
  wrapped in 128 bits. It now spills to numeric when the 128-bit sum would overflow.
- **RANGE frames over a bigint key in DESC order** with an offset past int8's range were
  empty, or held the wrong rows. A bound past the range is now past the end (FOLLOWING) or
  before the start (PRECEDING) in sort order; the key's direction was applied twice.
- **RANGE frames with infinite offsets:**
  - float8: the "every row" case of an infinite key moved against an infinite offset
    took the NaN rows too. They sort past +Infinity and are now left out.
  - numeric: the case was missing (Infinity minus Infinity was NaN: an empty frame). It
    is now handled as float's.
- **min and max of arrays reported anyarray** (pg_typeof `unknown[]`). Their type is now
  the argument's array type.
- **Float variances of Infinity and NaN, and float overflow,** now follow PostgreSQL's
  float8_accum:
  - an infinite or NaN input makes Sxx NaN (variance of Infinity and 1 was Infinity; of
    one Infinity, 0);
  - an overflow of finite inputs is 22003 (variance of 1e200 and -1e200 was Infinity);
  - sum(float4) adds in float4, and an overflow is 22003, as float4pl's.
- **ntile whose first row's count is NULL** gave NULL on every row. The count is now the
  first row's that gives one, with NULL before it, as PostgreSQL's window_ntile.

Costs: an integer variance's step gains an overflow check. The other changes are in
window frames and one-time binding.

Open:

- Type resolution of unknown NULLs in windows:
  - `lead(null, 1, i)` with an integer i is 42804 (PostgreSQL resolves integer);
  - `first_value(null)` gives text NULLs (PostgreSQL: 42804).
- **Error details.** The clause is wrong in messages for aggregates and windows in
  UPDATE SET, LIMIT and OFFSET ("WHERE"). FILTER on a window aggregate is reported as "not
  implemented for non-aggregate window functions". The SQLSTATE differs from PostgreSQL's
  for each of these:
  - windows in window definitions;
  - FILTER with an aggregate;
  - `lag(x)` without OVER, `count()`;
  - `sum(generate_series(...))`;
  - a ROWS offset over a column.
- **Too lenient:** a bigint offset for lag, lead, ntile and nth_value; a float8 RANGE offset
  over a numeric key; `lateral (select sum(t.x))` (Q-R6's outer aggregates); `count(all x)`
  is a syntax error.
- Frames whose start moves are quadratic (Q-R11's open item). At 100,000 rows,
  `min() over (range current row .. unbounded following)` takes 91 s, against
  PostgreSQL's 2 s.
- **Not implemented:**
  - named windows and window inheritance;
  - EXCLUDE;
  - IGNORE NULLS;
  - FILTER over windows;
  - string_agg as a window;
  - RANGE with interval offsets;
  - ordered-set and hypothetical-set aggregates;
  - regr_*, corr, covar_*, any_value, bit_and/or/xor;
  - avg and sum of interval;
  - string_agg of bytea;
  - HAVING without GROUP BY or aggregates;
  - ORDER BY ... USING;
  - multidimensional array_agg.


## Q-R34: arithmetic and casts (2026-12-12)

The reviewer compared about 57,000 statements with PostgreSQL 19:

- 35,000 random typed expressions, 2 to 4 deep, over constants and columns;
- 14,000 random numeric and float operations;
- about 450 hand cases at the integer boundaries and on numeric's scales, typmods, NaN,
  ±Infinity and exponent limits;
- 380 text inputs, 1,815 float outputs across extra_float_digits, 800 width_bucket cases,
  and the binary format.

No wrong integer or numeric value was found. Numeric past 38 digits (open since Q-R1,
lines above) matches PostgreSQL now, from factorial(1000) to 1e131071 and 131072-digit
input. Fixed (5), tested by `review_q34.sql`:

- NaN divided by zero was 22012. It is now NaN, as in float8_div, which raises only for
  a dividend that is not NaN. This was the largest group of differences in the random runs.
- A negative float base raised to NaN was 2201F. NaN arguments are now handled first, as
  in dpow: the result is NaN, except for 1 ^ y and x ^ 0.
- avg(float8) and avg(float4) never raised float8_accum's overflow: avg of 1e200 and 1
  was 5e+199, PostgreSQL's 22003. avg's Sxx is now kept and checked, as Q-R33 did for the
  variances.
- `<<` and `>>` took an int8 shift count; they now take only int4's (42883).
- The type name `dec` (gram.y's DEC) was missing.

Costs: avg(float)'s step gains the Sxx update (a multiply-add and a division per row).

Open:

- A minus applied twice to a constant is typed by its literal, not by PostgreSQL's
  doNegate folding. `-(-2147483648)` is 22003, where PostgreSQL gives a bigint.
- Functions taken that PostgreSQL rejects:
  - `round(float8, int)`, `trunc(float4, int)` and `div(float8, int)` (42883 in
    PostgreSQL);
  - `gcd(int2, int2)` and `generate_series(int2, int2)` (42725, ambiguous);
  - `2^-1` (PostgreSQL lexes `^-` as one operator).
- A literal's cast is evaluated at binding, before type errors and errors earlier in the
  select list: `select 1/0, 1e300::float4` is 22003, where PostgreSQL gives 22012. This is
  related to the open item on constant folding.
- float `%` names the coerced types in its 42883 message.
- float4 output differs from Ryu's shortest in tie cases (`44002766::float4` is
  `4.400277e+07`, PostgreSQL's `4.4002768e+07`), in about 1 in 30 random outputs. This is
  the float4 side of the open item on float8 output.
- `numeric(-1)` gives 42601, where PostgreSQL gives 22023.
- Not implemented:
  - to_char and to_number for numbers;
  - trigonometric and hyperbolic functions;
  - random, random_normal and setseed;
  - `@`, `|/` and `||/`;
  - width_bucket over an array, and format();
  - the money and bit types, int4range and numrange.


## Q-R35: dates, times and intervals (2026-12-12)

The reviewer compared about 18,000 cases with PostgreSQL 19 (C locale, TimeZone UTC
unless a case set another). They covered:

- to_char with 1,500 random patterns, and to_date / to_timestamp round trips;
- to_char of instants in 19 zones;
- 5,000 arithmetic and interval cases, and 3,000 interval × / ÷ float;
- the 2,160-case extract matrix, input edges, typmods and the binary protocol.

Fixed (8), tested by `review_q35.sql` and msqld's `review_q35`:

- **An interval's field qualifier was read as a column alias.** `interval '1' year` was a
  column named year holding 1 second. `INTERVAL 'x' fields`, `'x'::interval fields`,
  `CAST(x AS interval fields)` and column types now take PostgreSQL's opt_interval:
  YEAR, MONTH, DAY, HOUR, MINUTE, SECOND(p), YEAR TO MONTH, DAY TO HOUR | MINUTE |
  SECOND(p), HOUR TO MINUTE | SECOND(p) and MINUTE TO SECOND(p).
  - The typmod is PostgreSQL's: the range in the high half, the precision in the low;
    a precision alone keeps its old encoding.
  - A bare number is of the range's lowest field; MINUTE TO SECOND's `m:s` is minutes and
    seconds.
  - The value is truncated below the lowest field, as AdjustIntervalForTypmod does.
  - format_type gives `interval day to second(3)`.
  - YEAR, MONTH, DAY, HOUR, MINUTE and SECOND are keywords that are still names.
- **now(), current_date, localtimestamp and transaction_timestamp() changed between a
  transaction's statements.** They are now the transaction's clock: its first statement's.
  PostgreSQL's is the transaction's start.
- **The upper end of timestamp was not checked** by date::timestamp(tz), date + time or
  make_timestamp. 294277-01-01 was taken; it is now 22008.
- **justify_days, justify_hours and justify_interval wrapped silently** on overflow. They
  now raise 22008 at each step, as PostgreSQL's interval_justify_*.
- **A leap second was refused.** `:60` is now the next minute in a time, a timestamp and
  an interval, as in PostgreSQL. With a fraction it is still 22008.
- **to_char of a date shifted the day under a TimeZone west of UTC.** The date became
  timestamptz at UTC's midnight, then printed in the zone. It is now formatted as a
  timestamp.

Costs: none on a hot path. The transaction's clock is read once per statement in a
transaction.

Open:

- TimeZone, beyond to_char of a date (with Q-R13's "values written as UTC"):
  - to_char, to_timestamp(text, fmt) and to_timestamp(float) use the session's zone;
  - literals, casts, output, extract, date_trunc and make_timestamptz use UTC;
  - so `to_timestamp('2020-03-08', 'YYYY-MM-DD') = timestamptz '2020-03-08'` is false
    under America/Los_Angeles, and extract(hour) disagrees with to_char's HH24.
- statement_timestamp() equals now() in a transaction (a statement's clock is not kept
  apart).
- julian outside `extract(... from date)`: `extract(julian from timestamp)` and
  date_part('julian', ...) are 0A000.
- Input forms refused:
  - `'1/8/1999'` (M/D/Y with slashes);
  - ISO basic `'19550718T122319'`;
  - `'BC 11630521'`, `'1997.351'`;
  - `'z 17:08:58'::time`;
  - ISO's alternative interval format `'P0001-02-03T04:05:06'`, `'PT'`;
  - `'- 1 day'`.
- Interval input bounds:
  - `'9223372036854775807 microseconds'` is refused;
  - `'-2562047788:00:54.775808'` is taken;
  - the infinity sentinels are taken as finite.
- date_part('epoch', interval) rounds through numeric, where PostgreSQL sums in float8: the
  last digits differ.
- Accepted where PostgreSQL refuses:
  - `'02:32:23+1560'::time`;
  - `'2998-01-14-08'::date`;
  - `timestamp '294276-12-31' - timestamp '4714-11-24 BC'` (PostgreSQL: 22008).
- `date '5874897-01-01' > timestamp '294276-01-01'` is an error; PostgreSQL 13+ answers true.
- Casts and operators between time and interval: `- time`, `time * 2`, assignments between
  them, `date - time`.
- SQLSTATEs and messages differ (22P03, 22015 or 22007 against 22008 or 22009) for:
  - binary time out of range;
  - `'178956971 years'`;
  - `'+053015'`;
  - make_timestamp's NaN and make_time's message;
  - about 1,000 fuzzed invalid inputs.
- Interval fields: HOUR TO MINUTE's `'1:2'` and similar forms are read as PostgreSQL's
  bare forms only for a single number and MINUTE TO SECOND's `m:s`.
- Not implemented:
  - AT TIME ZONE and AT LOCAL;
  - timezone(zone, ts), and the zone arguments of date_trunc, generate_series and
    make_timestamptz;
  - SET TIME ZONE INTERVAL;
  - date_bin, isfinite, OVERLAPS, timeofday, pg_sleep, make_interval;
  - current_time(p), localtimestamp(p) and the bare current_time;
  - infinite intervals, and numeric ±Infinity from extract of infinite values;
  - DateStyle other than ISO, MDY; IntervalStyle other than postgres; timetz;
  - extract(week from interval).


## Q-R36: text, bytea and string functions (2026-12-12)

The reviewer compared about 27,000 statements with PostgreSQL 19 (C locale, UTF8):
- random calls over ASCII, multibyte, combining-mark, empty and NULL strings, and over
  table columns;
- 4,100 bytea cases;
- 3,000 indexed comparisons and LIKE prefixes at boundary code points;
- about 400 hand-written cases.

Fixed (5), tested by `review_q36.sql`:

- **`E''` strings made invalid text.** `\x`, octal, `\u` and `\U` gave raw bytes:
  - invalid UTF-8, NUL and lone surrogates were taken, stored in tables, and sent to
    clients;
  - a surrogate pair became CESU-8;
  - a short `\u` was its letter.

  Now as scan.l:
  - a pair is combined;
  - a short escape is 22025 with the hint;
  - a lone surrogate, NUL or a code point past U+10FFFF is 42601, at the escape;
  - bytes that are not UTF-8 are 22021 with the bytes named.
- **btrim, ltrim and rtrim with a set cut multibyte characters apart.** They compared
  bytes. Now they compare characters: `trim_chars`, shared with jsonpath's
  `.ltrim()`/`.rtrim()`/`.btrim()`.
- **quote_ident used this grammar's keywords.** About 90 words differed: user, any, char,
  int, time, values, to and others were left bare; drop and explain were quoted. It now
  quotes PostgreSQL 19's reserved, col_name and type_func_name keywords.
- **Error messages printed one byte of a multibyte character.** This hit bytea's hex input
  and decode's hex and base64. The invalid UTF-8 in the ErrorResponse broke a client's
  decoder. They now print the whole character.
- **`position(bytea IN bytea)` was 42883 naming strpos.** It now gives the byte position. The
  SQL form's column is named position, as in PostgreSQL.

Costs: none on a hot path. The literal check runs once per `E''` literal at parse time;
trim with a set compares characters.

Open:

- `U&''` and `U&""` (UESCAPE) are not parsed: `u&'3'` is the `&` operator on a column u.
- pg_get_keywords() lists this grammar's words, not PostgreSQL's. Its catcode is text, not
  `"char"`.
- The `"char"` type is bpchar(1).
- base64 decode:
  - data after `=` in a quantum is refused (PostgreSQL ignores it: `'YW=j'` is `\x61`);
  - `'Y==='` has another message;
  - missing padding is taken (known).
- bigint arguments are accepted by substr, left, right, lpad, rpad, repeat, split_part,
  chr and get_byte, where PostgreSQL has no such function (42883).
- `to_hex(smallint)` is taken (PostgreSQL: 42725).
- chr(-1) is 54000 (PostgreSQL: 22023); chr of a surrogate has another message.
- max(varchar) is varchar (PostgreSQL: text).
- `char 'abc'` is `'a'`.
- `SET standard_conforming_strings = off` is 22023 (PostgreSQL: 0A000).
- The zero-length identifier `""` is a plain syntax error.
- Missing:
  - format, translate, quote_literal, quote_nullable;
  - overlay ... PLACING, bit_length, `^@`;
  - unistr, normalize, is_normalized, casefold, parse_ident, to_bin, to_oct,
    string_to_table;
  - sha2 and crc32, and convert, convert_to and convert_from;
  - get_bit, set_bit, set_byte, bit_count, and bytea's reverse and trim;
  - `N''`, `B''`, `X''`;
  - multidimensional ARRAY constructors.


## Q-R37: DDL (2026-12-12)

The reviewer compared about 1,200 statements in 39 scenarios with PostgreSQL 19, and ran
two random-DDL fuzzers on both servers:
- a single table: 22 seeds, about 8,000 steps;
- tables, views, indexes and schemas: 13 seeds, about 5,500 statements.

Both fuzzers mixed in savepoints, rollbacks and msqld restarts on the same file. The
reviewer saw no data loss.

Fixed (6), tested by `review_q37.sql`:

- **Dropping the integer key of a clustered table broke its RIDs.** The rows kept the old
  keys as heap RIDs:
  - a key ≤ 0 failed the rebuild with XX000 "the rows' first RID is 1, not 0";
  - INT64_MAX left every later insert failing with XX000 until a restart.

  A clustered table's rows are now numbered from 1 in the new heap.
- **Subqueries in some clauses were not a view's dependencies.** Affected: a window's
  PARTITION BY, ORDER BY and frame offsets; an aggregate's FILTER and ORDER BY; DISTINCT
  ON, ORDER BY, LIMIT and OFFSET; a FROM function's arguments; JSON_TABLE's. As a result:
  - `DROP TABLE` was taken, leaving the view broken;
  - CASCADE skipped the view;
  - after `ALTER TABLE b RENAME`, the view read a new table named b.

  They are walked now. This closes Q-R24's ORDER BY/LIMIT item.
- **Generated names were not cut to 63 bytes.** Affected: `_pkey`, `_key`, `_check`, `_idx`.
  Identifiers that are typed are cut to 63 bytes, so such an index could not be named.
  Names are now made as by makeObjectName: the longer part is cut first, at a character's
  start, and the number goes after the label (key1, idx1).
- **CREATE VIEW took duplicate column names.** `select 1, 2` gave two `?column?` columns, and
  later reads were 42702. This is now 42701.
- **CREATE TABLE took conflicting declarations.** It now refuses them as PostgreSQL does:
  - `null not null` and `primary key null` are 42601;
  - two DEFAULTs are 42601;
  - `primary key (a, a)` and `unique (a, a)` are 42701.

  A key of the same columns as an earlier one is now one key:
  `primary key (a), unique (a)` and `unique unique` made two.
- **2BP01 lacked its DETAIL and HINT.** It now lists "view v depends on table t" in the
  dependents' order, and adds "Use DROP ... CASCADE ...".

Costs: none on a hot path.

Open:

- A named NOT NULL (`constraint nn not null`) is named `t_a_not_null`.
- An ADD COLUMN CHECK over several columns is named `y_d_check`; PostgreSQL names it
  `y_check`.
- System column names (ctid, xmin) are taken as column names.
- Unquoted non-ASCII identifiers are a syntax error.
- INSERT, UPDATE and DELETE on a view are 42P01 "does not exist"; there are no updatable
  views.
- Messages:
  - ADD COLUMN CHECK says "new row violates";
  - an aggregate in DEFAULT is reported as "in VALUES";
  - `DEFAULT a` is 42703 (PostgreSQL: 0A000);
  - a missing schema is 42P01 or 42704 (3F000);
  - a system catalog's ALTER or DROP is 42809 (42501);
  - DROP IF EXISTS's notice qualifies the name;
  - DROP SCHEMA's notices come in reverse order.
- Catalog output:
  - pg_get_constraintdef ignores pretty;
  - pg_get_indexdef drops DESC;
  - pg_get_viewdef's text differs;
  - some defaults print differently, and a varchar DEFAULT NULL is not kept;
  - index columns follow renames;
  - pg_rewrite is empty;
  - pg_depend, view_table_usage, view_column_usage and is_updatable/is_insertable_into
    are missing;
  - `::regclass` does not cut a long name.
- PREPARE of an INSERT with more `$n` than columns is taken.
- Missing:
  - ALTER COLUMN, ADD/DROP/VALIDATE/RENAME CONSTRAINT, several actions in one ALTER,
    ADD COLUMN with a key, ONLY, SET SCHEMA;
  - foreign keys, generated, identity and serial columns, sequences, NULLS NOT DISTINCT,
    DEFERRABLE;
  - WITH CHECK OPTION, updatable views, ALTER VIEW RENAME COLUMN;
  - expression, partial and INCLUDE indexes;
  - named WINDOW clauses, random().


## Q-R38: DML (2026-12-12)

The reviewer compared about 400 hand-written statements with PostgreSQL 19, and ran two
random workloads on both servers:
- `fd.py`: 11 seeds, about 7,500 DML statements over primary-key, unique and secondary
  indexes, with savepoints, rollbacks and reopens;
- `fb.py`: 9 seeds, about 4,000 bulk upserts and deletes, with reopens after SIGKILL.

Table contents, point reads, range reads and counts were compared after every step and
agreed. The reviewer found no wrong data in the core DML. ON CONFLICT, RETURNING and
UPDATE/DELETE agreed, including Halloween cases on index scans.

Fixed (5), tested by `review_q38.sql` and msqld's `review_q38`:

- **A prepared statement's result changed after DDL.**
  - A prepared INSERT, UPDATE or DELETE ... RETURNING ran with the table's new columns
    after ALTER TABLE. Its rows no longer matched its RowDescription (psql: "unexpected
    field count"), and the row was written. Q-R16's check covered SELECT only.
  - A column that kept its type but changed its name was not caught either.

  Both are now 0A000 "cached plan must not change result type", before any write. The
  names are compared too, as in equalTupleDescs. SQL PREPARE of a DML statement fixes its
  RETURNING at prepare, as PostgreSQL's resultDesc does.
- **The tags of DML portals did not count each Execute.**
  - A RETURNING portal run over several Executes ended with the whole run's
    `INSERT 0 5`; a finished one repeated it.
  - A finished portal of no rows run again repeated its tag; PostgreSQL gives 55000
    "portal cannot be run".

  The tag's count is now the Execute's rows, any finished portal of rows gives 0, and the
  no-rows case is 55000.
- **CHECK and NOT NULL ran for every row before uniqueness.** `values (1,...), (2,-1,...)`
  reported the second row's 23514 before the first row's 23505. Constraints are now checked
  row by row, as in PostgreSQL: the rows before a failing CHECK get their key checks first.
  This covers INSERT and ON CONFLICT.
- **DML and TRUNCATE on a view or a catalog said 42P01 "does not exist".**
  - A view's INSERT, UPDATE and DELETE are now 55000 "cannot insert into view" (no view is
    updatable here); its TRUNCATE is 42809.
  - A system catalog's is 42501 "permission denied: ... is a system catalog".
- **ON CONFLICT ON CONSTRAINT took a CREATE UNIQUE INDEX's name.** It is now 42704, as in
  PostgreSQL. A CHECK's name is 42809 "has no associated index".

Costs: none on a hot path. A DML statement's RETURNING shape is compared once per run.
SQL PREPARE of a DML statement binds it once more.

Open:

- RETURNING subqueries on the ON CONFLICT path see the statement's own writes (Q-R4's
  item, now DO NOTHING and the inserted rows too). Computing RETURNING before the writes
  needs the per-row decisions made first.
- Simple views are not updatable.
- Missing:
  - MERGE;
  - `RETURNING old.*/new.*` and `ON CONFLICT DO SELECT` (PostgreSQL 19);
  - `SET (a, b) = ...` and `SET col = DEFAULT` in DO UPDATE;
  - WHERE CURRENT OF;
  - ONLY;
  - TRUNCATE RESTART IDENTITY/CASCADE;
  - OVERRIDING;
  - tableoid, ctid, xmax;
  - `row(t.*)`;
  - writable CTEs, UPDATE FROM and DELETE USING (known).


## Q-R39: crash consistency of msqld's store (2026-12-12)

msqld keeps one memory store and writes it whole to `--db`:
- at CHECKPOINT;
- every `--checkpoint-interval` seconds, when no transaction holds the database;
- when it stops.

A write is a new file, fsynced, renamed over the old one, then the directory is fsynced.
The reviewer's kill loops (kill.py) modelled every committed state and ran:
- 1,500 iterations at interval 3600, 600 at 1, and 600 at 0, about 33,000 committed
  transactions in all;
- workloads of DML, DDL (tables, indexes, columns, views, renames), CHECKPOINT in and out
  of blocks, and temporary tables in a second session;
- kill -9 on a timer, 0–5 ms after COMMIT, 0–30 ms after CHECKPOINT, and in the middle of
  transactions; about 85 kills fell inside a save.

After each kill:
- the file opened;
- the recovered state was a committed one, at or after the last acknowledged checkpoint;
- no transaction was partly visible;
- scans, index lookups, ranges and counts matched the model;
- the catalog matched the data;
- no temporary schema was left.

Damaged files were refused cleanly: 400 cut, flipped, zeroed or grown copies, 300 copies
of the live file (all opened) and in-progress temporary files.

Fixed (1), tested by the unit test "the files of saves a crash cut short are removed at the
open":

- **A save cut short by a crash left its temporary file for good.** `<db>.tmp.<pid>.<n>`
  could be up to a whole database. The reviewer saw 3 to 17 of them pile up per database in
  300 kills. Opening a database now removes the files of this form whose process is gone
  (`kill(pid, 0)` is ESRCH). It keeps a live process's file and names of another form.

Costs: one scan of the database's directory at open.

Open:

- A session idle in a transaction defers every timed checkpoint, without limit: no
  idle-in-transaction timeout. kb/embedded-sql.md now says so; it said "every 60 s".
- REINDEX, VACUUM and ANALYZE do not mark the database changed. No data is lost: REINDEX
  rebuilds the same content.
- Q-R15's items stand: a crafted file with a valid checksum, and no lock between two
  processes on one file.


## Q-R40: indexes and the planner's choices (2026-12-12)

The reviewer compared three ways: msqld with an index, msqld without it, and PostgreSQL 19.
- **72,000 single-table queries** over 120 random schemas of 15 types:
  - each schema had 2 to 5 indexes: multi-column, DESC, built before or after the data;
  - the values included boundaries, cross-type constants, IN with NULLs and duplicates,
    BETWEEN, LIKE, NOT and OR;
  - TLP partitions and ORDER BY/LIMIT/OFFSET in order were part of these.
- **27,000 joins**, 9,058 of them on an inner index path, plus **30,000 correlated
  subqueries**.
- **17,754 DML and DDL steps**:
  - upserts, updates of keys on clustered tables, savepoints;
  - CREATE, DROP, RENAME and REINDEX of btree and GIN indexes, ADD and DROP COLUMN,
    reopens;
  - after each step, forced lookups and ranges were compared with a scan and with
    PostgreSQL.
- **Bulk tables** of up to 120,000 rows, over 11 seeds.
- **About 850 hand cases**: GIN on jsonb and arrays, and each type's boundaries.

No index path ever gave another result than the scan.

Fixed (1), tested by `review_q40.sql`:

- **An IN list of numbers against a real column missed values.** `k in (0.1, 2)` on a real
  `k` gave only 2, with or without an index, and `not in` was wrong the same way. The
  items' type was built pair by pair, and real with numeric made double: 0.1::real is not
  0.1::double. PostgreSQL takes select_common_type of the operand and the items, which is
  real. A list of two or more numbers now takes the highest of int2 < int4 < int8 <
  numeric < real < double. A single item stays `=`, as in PostgreSQL.

Costs: none at run time; binding only.

Open:

- A WHERE on the preserved side of an outer join is not pushed below the join:
  - `a left join b ... where a.id = 8` scans a (81 ms at 200,000 rows against 0.2 ms);
  - it evaluates the ON for every row, so `a.x + 1` can be 22003 where PostgreSQL never
    computes it.

  The outer join is one unit, bound before the WHERE (binder.cpp's from_clause). This is
  the "no push-down" class.
- Index paths not taken (performance):
  - `id = 8 or id = 9` (the IN form is);
  - `int_col = 8::bigint`;
  - `is not distinct from`;
  - min/max;
  - a view, subquery, CTE or UNION ALL with an outer WHERE;
  - EXISTS not decorrelated (a probe per row).
- Smaller mismatches:
  - `oid_col = -1` (PostgreSQL reads 4294967295);
  - `int[]_col in ('{1}', '{}')` is 42846;
  - `array['-0', 0, '-Infinity']::real[]` is 22P02;
  - a date at its upper end compared with a timestamp is 22008.
- Index DDL:
  - `nulls first` is accepted and dropped, as DESC is in pg_get_indexdef;
  - `collate "C"` is a syntax error.

Series 4 (Q-R31..Q-R40) is complete.
