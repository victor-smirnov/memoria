# A session's store

Status: approved 2026-12-14 (the user confirmed: temporary relations go to the session's
store, `ROLLBACK TO` across temporary writes is 0A000). Revised 2026-12-14 by the user:
spills go to the session's store too (SS6, section 7), since a file's `pwrite` and `pread`
block the event loop; forward-only cursors become fibers. SS6 approved 2026-12-14. Asked by the user on 2026-12-13: «Надо сделать специальный
сессионный стор (на основе того же OLTPStore, а не отдельный стор), в который делать
спиллинг промежуточных резалтсетов и в котором создавать временные таблицы.»

## 1. What there is now

**Spills.** A statement past work_mem writes rows to temporary files (docs/sql-work-mem.md:
W2 to W5): an external sort's runs, a hash aggregate's partitions and a hash join's batches.
Each file is a `SpillFile` (lib/spill.cpp): an `O_TMPFILE` in TMPDIR (else a named file,
unlinked at once), appended through a buffer and read at offsets, gone when closed. Rows are
`RowCodec` bytes. Eight operators are not bounded yet (sql-work-mem.md, "Not bounded yet"):
DISTINCT and set operations' `RowSet`s, the window's input, a recursive CTE's log, a join's
inner side without hash keys, subquery caches, ordered aggregates' rows, a cursor's results,
and a single group's `string_agg`.

**Temporary tables** (docs/sql-temp-tables-design.md, TT1 to TT3). They are ordinary
relations of the database's store, in the session's schema `pg_temp_N` of the database's
catalog. So:
- creating, writing or dropping one takes the database's one writer (msqld's sessions wait
  for each other's temporary tables);
- a READ ONLY transaction cannot write them (PostgreSQL's can);
- their blocks go through the database's checkpoints and its cache budget;
- a session's end drops them in a transaction of its own;
- a file a killed process left keeps them until its next open, which drops them.

**The rule** (the user, 2026-12-13, memory `state-in-snapshot`): a database's mutable state
lives in its snapshot. A session's temporary relations are not the database's state: no
other session sees them and none outlives its session. Today they are in the database's
snapshot all the same.

## 2. The design

**SS-1. One store a session, an OLTP store.**
- A session gets its store at the first use: its first temporary relation, or its first
  spill.
- The store is an `IOLTPStore` (`create_oltp_store`), the same implementation as msqld's
  database stores, with no store of its own kind. It differs only in its parameters and
  lifetime:
  - **File.** `TMPDIR` for an embedded database (spills' place today). msqld uses
    `--temp-dir`, by default `<data>/tmp` for `--data DIR`, else TMPDIR.
  - **Name.** `msql-session-<pid>-<n>.mma`.
  - **No durability.** Its commits are never consistency points (`ConsistencyPoint::NO`),
    and a commit without one writes nothing (docs/oltp-store-design.md, A4). Its blocks
    reach the file only when its cache evicts them (the write-back of W3). It is never
    flushed, and a crash may leave its file in any state.
  - **No read contexts.** Only its session reads it, on the session's thread (msqld's
    session runs on its database's thread, P3.2).
  - **Cache.** Bounded by `temp_buffers` (PostgreSQL's setting, 8MB by default, a session's
    own; it can change only before the session's first use of temporary tables, as
    PostgreSQL's). The cache is not part of `--cache-budget` (docs/
    msqld-cache-budget-design.md), which divides the databases' caches. msqld's
    `msql_caches` lists the session stores in rows of their own.
- **End.** The store is closed and its file removed at the session's end: msqld's
  connection end, `Database::close()`, `DISCARD TEMP | ALL` (which drops the temporary
  relations and, with no spill open, the store).
- **Files a crash left.** A file of a process that is gone is removed:
  - by msqld at its start (in `--temp-dir`, names with a pid not alive);
  - by an embedded open of a database, in TMPDIR.

  The file is kept named, not unlinked at once, so that this can be checked and the store
  can be reopened by path. *Open question 1 below.*

**SS-2. Temporary relations in the session's store.**
- **Catalog.** The session's store has a catalog of its own, in its snapshot, with the same
  containers as a database's (`Catalog`, its relations, indexes and views). Its one schema
  is the session's `pg_temp_N`. The database's catalog no longer has `pg_temp_*` schemas.
- **Names**, as TT-2: the temporary schema is searched first unless the path names
  `pg_temp`. `Storage` resolves a name in two catalogs, and a relation knows its store.
- **OIDs.** A temporary relation's OID is the session's from a range the database's OIDs
  never reach, so the catalog's views (`pg_class`, `pg_namespace`, `pg_attribute`, ...)
  give the session's relations beside the database's, with no clash. That range is
  `0x8000_0000 + n * 2^20` for session `n`. It is local, so it is not kept in either store.
- **What reads what.**
  - A query joins temporary and database relations: its scans take containers of two
    snapshots, the transaction's of the database and the transaction's of the session's
    store.
  - A temporary view may read both.
  - A database view or constraint never reads a temporary relation (TT-2's temporary view,
    PostgreSQL's 0A000 for a foreign key).
- **Transactions.** The session's store has its own writable snapshot, opened at the first
  temporary write of a transaction.
  - **Commit.** The database's commit first, then the session store's (no consistency point:
    no IO, nothing that can fail but memory). A failed database commit rolls back both.
  - **Rollback** rolls back both.
  - **ON COMMIT** (TT-3) acts in the session store's snapshot before both commits.
  - A transaction that writes only temporary relations never takes the database's writer.
    It commits without the database's commit, so it neither waits nor makes a group
    commit, and it may be READ ONLY (as PostgreSQL's).
- **Savepoints.** The database's stores give them only on the memory store (msqld: 0A000,
  P0). In the session's store, `ROLLBACK TO` a savepoint made before a temporary write of
  the transaction is 0A000 "rolling back temporary relations to a savepoint is not
  supported". This is new on a memory database: TT's temporary relations were the memory
  store's. *Open question 2.*
- **Concurrency.** msqld's sessions write their temporary relations at the same time, each
  in its own store. The one writer applies to each store, as everywhere.

**SS-3. Spills in the session's store.**
- **Where.** A statement's spills are containers in a writable snapshot of the session's
  store, made for the statement (a branch of its head) and dropped at the statement's end,
  its error or its cancel. It is never committed, so its blocks are freed as a rollback's.
- **Which container.** A spill is append-then-scan, with reads at an offset (a merge's runs,
  a partition, a batch). The container for that is BTSS's byte stream (`Vector<UByte>`, or
  a multimap of runs: *open question 3*). `RowCodec` bytes go in unchanged and `SpillReader`
  reads them through a container iterator. `SpillFile`'s interface stays and is the one
  switch.
- **Cost.** A container's append through a B+tree leaf against a buffered `write`: stated
  with instruction counts on W-L3's probes before the switch, and the page cache's copy
  against the store's cache. If the container costs more than 10% over the file on those
  probes, spills stay files and only the unbounded operators below use containers. The
  numbers decide.
- **The unbounded operators** (sql-work-mem.md's list) get the session's store:
  - DISTINCT and set operations' `RowSet`: a `Set` of the row's bytes, in the store's cache
    past work_mem;
  - the window's input and the recursive log: a stream as above;
  - a cursor's results (and `WITH HOLD`, which outlives its transaction: PostgreSQL's
    tuplestore) and the embedded `step()`'s: a stream.

  Each is its own stage, measured as W1 to W5 were.

**SS-3 measured (2026-12-14): spills stay files.** `benchmarks/session_spill_bench` writes
2M rows and reads them back. One way is a buffered `O_TMPFILE` read with pread
(`SpillFile`'s). The other is a `Multimap<BigInt, UTinyInt>` in a never-committed writable
snapshot of an OLTP store with an 8 MiB cache, appended with `append_entries` and read with
`ctr::cursor` (the SQL engine's clustered scan). build/release, `perf stat -e
instructions:u`, setup subtracted:

| rows × bytes | file, instructions | store, instructions | ratio | /dev/shm, ms (write + read) | NVMe 970 Pro, ms |
|---|---|---|---|---|---|
| 2M × 48 | 380 M | 8,198 M | 21.6× | 70 vs 900 | 66 vs 2,874 |
| 2M × 200 | 881 M | 21,384 M | 24.3× | 247 vs 2,835 | 241 vs 9,765 |

- The store's cost grows by about 43 instructions a byte of a value. In the profile, a third
  goes to filling the input buffer a byte at a time and to the batch provider, and the rest
  is spread: block hashes, malloc, the kernel's page faults.
- That is twice the 10% bound, and more, so spills stay temporary files, and the unbounded
  operators spill to files as W2 to W5 do: a set operation's `RowSet` by partitions, as W4's
  hash aggregate; the window's input, the recursive log and a cursor's results as
  `SpillFile` streams.
- The session's store keeps the temporary relations (SS-2). A session's spill files go in
  the directory of its store's file (`--temp-dir`), so one place has all of a session's
  files.
- **The same cost is an INSERT's.** Tables are the same `Multimap<…, UTinyInt>` (T-c1), so a
  200-byte row costs about 10,000 instructions in the container's append. That is an item
  for the containers' write path (docs/packed-performance.md), not this design.

## 3. What changes for whom

- msqld: temporary relations stop taking the writer, a session's temporary DDL stops
  publishing catalog versions (P2) to the others, and spills move from TMPDIR to
  `--temp-dir`.
- Embedded: the same; and a database file no longer gets temporary relations. A file a
  killed process left still has `pg_temp_*` schemas from before this change: the open's
  cleanup (TT-4) stays, for such files.
- `pg_class.relpersistence = 't'`, `pg_my_temp_schema()`, `pg_is_other_temp_schema()`,
  `DISCARD`, `ON COMMIT`: as now.
- Known differences from PostgreSQL (pgdiff expected): ROLLBACK TO across temporary writes
  (SS-2).

## 4. Laws and tests

- **SS-L1, isolation and lifetime.** TT's laws (docs/sql-temp-tables-design.md 3) hold, and:
  - two msqld sessions write their temporary tables at the same time, neither waits;
  - after a session's end its file is gone;
  - after SIGKILL, msqld's restart removes the files.
- **SS-L2, transactions.** A commit, a rollback and a failed database commit (an injected
  error) leave temporary and database relations as one transaction would. A READ ONLY
  transaction writes temporary relations. A temporary-only transaction does not wait for
  another session's writer.
- **SS-L3, spills.** W-L1 to W-L4 (docs/sql-work-mem.md) with spills in the store: at
  64kB, results equal those at 1GB, and after the statement, its error or its cancel the
  store's snapshot is gone and its blocks are free (the store's check: no block reachable
  but the head's).
- **SS-L4, memory.** A session's memory for spills and temporary relations stays under
  work_mem plus temp_buffers plus a constant (msqld's RSS, sql-work-mem.md W-L3's probes).
- **SS-L5, no durability.** A session store makes no `fdatasync` and no FUA write (strace on
  a run of temporary DML and a spill).
- Each law has its test, and each refusal its message test.

## 5. Stages

| stage | content |
|---|---|
| SS1 | the store's lifetime: made at first use, `temp_buffers`, the files, removal at end and after a crash, `msql_caches` rows, `--temp-dir` |
| SS2 | temporary relations moved: the second catalog, names, OIDs, the catalog views, two-store transactions, ON COMMIT, DISCARD, the savepoint refusal |
| SS3 | spills: measured, kept as files (2026-12-14); their files in `--temp-dir` |
| SS4 | the unbounded operators spilled to files, one at a time, each measured (done: SS4a-c 5.2, SS4d-g 5.3) |
| SS5 | the laws' tests, pgdiff and temp.sql again, costs (temp.sql: 5.4) |
| SS6 | spills in `Vector<UBigInt>`s of the session store; cursors: fibers, SCROLL rows in a heap table (section 7) |

## 5.1 SS1 and SS2 as built (2026-12-14)

- **The store** (`SessionStore`, storage.cpp) hangs on the session's `TempSchema`, so it goes
  with the session: `Database::drop_session_store()` (msqld's connection end, `close()`), or
  the last holder of the schema. Its file is `<dir>/msql-session-<pid>-<n>.mma`, `<dir>`
  msqld's `--temp-dir` (by default TMPDIR, else /tmp; `Database::set_temp_dir`). Not
  `DIR/tmp` under `--data DIR`, as SS-1 first said: the files of that directory are its
  databases. The cache is `temp_buffers` (at least 1 MiB). A file whose pid
  is not alive is removed by msqld at its start and by a process's first session store in
  the directory (`Database::remove_dead_session_files`).
- **Numbers.** A temporary object's RID and a temporary container's number are 2^48 or
  more (`TempBase`); a database's never get there. So the number alone chooses the store:
  `heap()`, `clustered()` and `index_ctr()` find a container on the session store's snapshot
  (`reader_of`), and the catalog's documents of a temporary object (its `Objects`, `Names`
  and `Depends` entries) are in the session store's own catalog containers, at RID − 2^48
  there (`objs`). The session's PostgreSQL OIDs are a range of 2^20 above 2^31.
- **The catalog.** The session's catalog is the published version plus its temporary part
  (`with_temp`). A commit publishes the version without that part (`strip_temp`) and keeps the
  part as the session's committed one; a rollback takes the published version and adds the
  committed part again. Another session no longer sees this session's `pg_temp_N`: not in
  its `pg_namespace` or `pg_class` (PostgreSQL's lists them), and a name qualified by it is
  0A000 "cannot access temporary tables of other sessions" whether the relation exists or
  not (PostgreSQL's is 42P01 for one that does not).
- **Transactions.** The session store's writer begins at the transaction's first temporary
  write (what was read before keeps reading the view, as the database's writer). Its commit
  follows the database's, with no consistency point; a rollback rolls back both.
  `ROLLBACK TO` a savepoint made before a temporary write is 0A000.
- **SS2b: temporary-only statements** (`temp_only`, database.cpp). A statement whose
  names are all the session's temporary relations does not take the database's writer at
  its start: INSERT, UPDATE, DELETE, COPY FROM, TRUNCATE, DROP, ALTER, RENAME of them,
  CREATE INDEX on one, CREATE TEMP TABLE | VIEW | SEQUENCE. Its commit is the session
  store's alone, and its catalog change is not published (no other session binds again).
  A statement the names do not settle takes the writer as before: one calling nextval or
  setval (the sequence may be the database's), a view made temporary by what it reads.
- **READ ONLY.** INSERT, UPDATE and DELETE of temporary tables run in a READ ONLY
  transaction (PostgreSQL's `ExecCheckXactReadOnly`); DDL there is 25006, as PostgreSQL's.
- msqld's transaction lock of a memory-store database (docs/msql-design.md) still orders
  every statement; an OLTP database has none.
- **SS-L5, no barriers.** `SWMRParams::no_sync()` (a store made to be thrown away): its
  `FileDevice` makes no `fdatasync`, no FUA write (RWF_DSYNC) and does not sync its
  directory. Before it, making a session store cost 9 barriers (the store's format and its
  first consistency point), its commits none. tests/msqld/session_store_test.py checks it
  with strace on msql (msqld's IO goes through io_uring, which strace does not see), and
  SS-L1 there: a file a session, removed at its end, a killed server's removed at the
  restart.
- **Costs** (build/release, `perf stat -e instructions:u`, msql: a table of 1M rows
  inserted by INSERT ... SELECT from generate_series, then a scan): a database table
  10,735.8 M before the change, 10,734.5 M after; the same as a temporary table 11,342.0 M
  (+5.7%: the session's OLTP store with an 8 MiB cache against the memory store), the same
  peak RSS (256 MB, the INSERT's). 300 rounds of 5,000 rows inserted and deleted keep the
  session store's file at 4 MiB (O7's young blocks are freed without consistency points).
- Tests: tests/unit/sql_session_store_test.cpp (SS-L1, SS-L2, the savepoint refusal, the
  file's life).
- Spills use the same directory (`SpillFile::create`).

## 5.2 SS4 as built

**SS4a (2026-12-14): DISTINCT, DISTINCT ON, UNION** (exec.cpp, `run_distinct`).
- DISTINCT and UNION (not ALL) keep their keys in a `RowSet` until work_mem; then a row of a
  key not seen goes, as its row, to one of 32 spill files by its key's hash (W4's
  partitions, the hash's next 5 bits a level, 6 levels), and each file is made distinct
  after the rows in memory. A row is given when its key is first seen, so the rows of
  memory come first; neither has an order without ORDER BY.
- DISTINCT ON over its ORDER BY (the binder's 42P10 makes its keys lead the sort): a key's
  rows are together, so only the last key is kept and the first row of each is given, no
  set. Without ORDER BY it is a DISTINCT by its keys, as above (a partition keeps its rows'
  order, so a key's first row is still the one given).
- Probe (build/release, `perf stat -e instructions:u`, msql, three queries: DISTINCT of
  200,000 keys of 3M rows; a UNION of 2 × 1M rows; a DISTINCT ON of 1,000 keys of 1M
  sorted rows): 9,408.9 M before; after, work_mem 1GB (no spill) 8,586.8 M (−8.7%: the
  sorted DISTINCT ON's set gone), the default 4MB (they spill) 10,497.0 M. Peak RSS at
  4MB against 1GB: the UNION 84 MB against 126 MB, the DISTINCT ON 81 against 106 (its
  sort spills).
- Test: tests/unit/sql_work_mem_test.cpp, "SS4, DISTINCT and set operations' partitions"
  (SS4b's queries too): at 64kB
  the rows equal those at 1GB, a spill file open, none left after.

**SS4b (2026-12-14): INTERSECT, EXCEPT [ALL]** (exec.cpp, `run_setop`), as a hash join's
batches (W5):
- The right side's distinct rows and their counts are in a `RowSet` until work_mem; then a
  right row of a key not there goes to one of 32 partitions by its hash.
- A left row of a key in memory is decided there. One of another key goes to the left
  partition of its hash when that partition has right rows; none means its key is not on
  the right, and it is decided at once.
- EXCEPT's emitted rows (the distinct ones not on the right) are bounded the same way:
  past work_mem a row not emitted yet goes to its left partition. Each pair of partitions
  is then a set operation of its own, the hash's next bits, 6 levels.
- A key is wholly in memory or wholly in one pair of partitions, so the counts of ALL and
  the distinctness of the others hold.
- Probe (msql, `instructions:u`: an INTERSECT of 1M rows against 1M, an EXCEPT of 1M
  against 500,000, an EXCEPT ALL of 1M against 500,000): 4,693.5 M before; 4,740.7 M at
  1GB (+1.0%, about 19 instructions a row: the sides' rows through a `std::function`, the
  size checks); 6,819.3 M at 4MB, spilled, peak RSS 165 MB → 98 MB.

**SS4c (2026-12-14): a window node's input** (exec.cpp, `run_window`), when its functions
share PARTITION BY keys (equal canonical keys; the first function's expressions):
- The input is kept in `Rows` until about a third of work_mem (the functions' keys and
  values beside the rows take about twice as much); then the rows kept and the rest go to
  32 files by those keys' hash, a partition's rows in one file, each file a window node's
  input of its own (the hash's next bits, 6 levels).
- The rows go out by partitions of the hash, each in the last function's order; without
  ORDER BY a query has no order (PostgreSQL's comes from its sort, as before at small
  sizes).
- Without a common key (`row_number() OVER (ORDER BY x)` beside another PARTITION BY, or
  no PARTITION BY) the input stays in memory: still in sql-work-mem.md's "not bounded".
- Found by its test: `own()` copied a string's bytes but not a long numeric's, so a
  window's `max(n)` of numerics longer than 18 digits viewed its state's buffer, freed at
  the next partition (garbage; the test's process grew until the OOM killer). Fixed in
  eval.cpp; a check in the test, clean under valgrind.
- Probe (msql, `instructions:u`: `row_number()` over 1M rows in 1,000 partitions, a
  `ROWS 2 PRECEDING` sum over 1M rows in 50): 11,089.9 M before; 11,147.8 M at 1GB (+0.5%:
  the input through a `std::function`, the size checks); 12,283.3 M at 4MB, spilled, peak
  RSS 237 MB → 94 MB.

## 5.3 SS4d-SS4g design: the rest of the unbounded operators (2026-12-14)

What sql-work-mem.md still lists as not bounded, after SS6d's recursive CTE and cursors.
Each works in memory up to work_mem as before (the same instructions there, measured);
only past it does it take the external way, on the session store's spills (SS6).

**SS4d: a join without hash keys** (a nested loop: CROSS JOIN, `ON a < b`).
- The inner side is kept in `Rows` until work_mem. Past it, the rows kept and the rest
  go to one spill.
- The outer rows are then read in blocks of up to work_mem (decoded once). Each block
  makes one pass over the spill, every inner row against each of the block's rows: a
  block nested loop. The inner side is read ⌈outer / block⌉ times, not once per outer row.
- LEFT and FULL: a block's rows matched are a bit each, the unmatched given after its
  pass. RIGHT and FULL: an inner row's match is a bit of the spill's rows (one bit a row:
  the one part still growing with the input, 1/8 byte a row), the unmatched given after
  the last block.
- The rows come out inner-major within a block; without ORDER BY there is no order
  (the planner adds a sort for ORDER BY always; no node relies on a join's order).

**SS4e: subquery caches** (`SubCache`, eval.cpp: a correlated subquery's result per
correlation key).
- A cache is a cache: past work_mem (its keys, its results' sets and strings) it is
  emptied and filled again, results computed again on a miss. Only that subquery's
  cache, and never while one of its results is being made (a nested evaluation).
- One result past work_mem: an `IN (SELECT ...)` of many rows (its `RowSet`). Past it
  the set's rows go to an external sort by their hash (SS4f's sorter) into one spill,
  with a sparse index in memory: the first hash of each 4 KiB of rows and its offset.
  A probe reads one such piece (a descent and some 4 KiB decoded) and compares the rows of
  its hash. NULLs (`has_null`, a row value's `partial`) are kept as before. PostgreSQL
  rescans the subquery for every probe instead (a plain subplan, O(N·M)).

**SS4f: ordered aggregates** (`string_agg(x, ',' ORDER BY y)`, `array_agg(... ORDER
BY)`, the json aggregates': their (group, keys, arguments) rows kept, sorted after the
input).
- The sort becomes the external sort of W3, taken out of `run_sort` as a class of its
  own, `ExternalSort` (rows appended, runs to a spill past a budget, the merge giving
  them in order); `run_sort` uses it (its instructions measured before and after).
- Each ordered aggregate's rows go to its sorter, each sorter's budget a share of
  work_mem; W4's partitions still bound the groups.
- A single group's `string_agg` and `array_agg` are a value being made: the result is
  one value and is not spilled. PostgreSQL's limit on a value, 1 GB, is checked
  (54000, "out of memory", "Cannot enlarge string buffer ...", as PostgreSQL's).

**SS4g: windows without a common PARTITION BY** (`row_number() OVER (ORDER BY x)`, two
functions of different partitions).
- Past the budget (SS4c's, a third of work_mem) the node becomes PostgreSQL's chain: for
  each function in turn, its rows (the input's columns, the values of the functions before
  it) through an `ExternalSort` by its partition and order keys. The sorted stream is cut
  into partitions. Each partition's values are computed by `window_values` as now, appended
  to its rows, and the rows go on to the next function's sorter (the last function's to
  the output, in its order, as now).
- A partition is kept in memory while its values are computed. A partition past the
  budget (no PARTITION BY over a large input is one partition) is computed as it streams
  when its function needs only rows behind it and its peers:
  - `row_number`, `rank`, `dense_rank`;
  - `lag`, and `lead` with a constant offset (a queue of that many rows);
  - aggregates whose frame starts at UNBOUNDED PRECEDING and ends at CURRENT ROW.
- Any other function (`ntile`, `percent_rank`, `cume_dist`, frames reaching FOLLOWING
  rows, `first_value`, `last_value`, `nth_value`) keeps such a partition in memory. That
  remains listed in sql-work-mem.md, the partition's size its bound.

Laws: for each stage, a test at work_mem 64kB against 1GB (equal multisets, and equal
order where the query gives one), a spill open during it and none after (SS-L6); the
probe's instructions before and after at 1GB (no spill) and 4MB.

### 5.3.1 SS4d as built (2026-12-14)

- exec.cpp, `run_hash_join` and `run_block_nested_loop`. Without hash keys the inner rows'
  bytes are checked every 1,024 rows, as a hash join's. Past work_mem they all go to one
  spill, and the outer rows are joined to it in blocks of up to work_mem (the rows' bytes,
  16 bytes and their decoded values each), as 5.3 says.
- A hash join keeps W5's way: its partitions past depth 4 are still joined in memory.
- Probe (build/release, msql, `instructions:u`, spills in /dev/shm). Three nested loops
  over a 200,000-row inner side: an inner join of 60 outer rows, a LEFT of 40, a RIGHT of 40.

  | | instructions | peak RSS |
  |---|---|---|
  | before | 37,426.2 M | 102 MB |
  | after, 1GB | 37,441.4 M (+0.04%) | 102 MB |
  | after, 4MB, spilled | 35,051.3 M (−6.3%) | 94 MB |

  The block's pass decodes an inner row once for all of the block's rows, where the loop in
  memory decoded it once per pair.
- With a wider inner side (400,000 rows of 230 bytes, 20 outer rows) the peak RSS is
  186 MB at 1GB against 98 MB at 4MB (msql alone: 76 MB). The instructions are 26.4 G
  against 28.1 G (+6.7%: the spill written and read).
- With the spill on a disk (/tmp), the same query takes 34.0 G. The extra is the
  reactor's spin while it waits for the store's reads, as SS6e's 7.3.8 measured.
- Test: tests/unit/sql_work_mem_test.cpp, "SS4d, a block nested loop against the nested
  loop in memory". At 64kB, inner, LEFT, RIGHT, FULL and CROSS joins give the same rows as
  at 1GB, with a spill open during the run and none after. A LIMIT that stops inside a
  pass leaves no spill.

### 5.3.2 SS4f as built (2026-12-14)

Built before SS4e, whose large IN sets use this sorter.
- `ExternalSort` (exec.cpp) is W3's sort taken out of `run_sort`:
  - rows appended, a run of a spill when they pass the budget;
  - `finish` merges the runs and the rows in memory, 64 ways at most, stably.
  - `run_sort` keeps its top-N (the rows trimmed to the bound, the boundary) over the sorter's
    rows.
- An ordered aggregate's (group, keys, arguments) rows go to a sorter of their own, by
  group, then the keys. Each sorter's budget is work_mem / (ordered aggregates + 1), at
  least 64 kB. W4's partitions still bound the groups; their check counts the sorters' rows
  in memory.
- `array_agg`, `json_agg` and `json_object_agg` stop at 1 GB, as `string_agg` (Q-R8):
  54000.
- Probe (build/release, msql, `instructions:u`, spills in /dev/shm):
  - **Sorts.** A sort of 1M md5 strings, and a top-100 of 1M.
    - 1GB: 11,291.8 M before, 11,121.7 M after (−1.5%).
    - 4MB: 13,466.8 M before, 13,546 to 14,149 M after over three runs. The spread is the
      reactor's spin while it waits for the spill's reads.
  - **Ordered aggregates.** `string_agg(... ORDER BY)` over 1,000 groups of 1M rows, and one
    group's `string_agg` and `array_agg` over 500,000 rows (q.sql of the probe).

    | | instructions | peak RSS |
    |---|---|---|
    | before, 1GB | 31,118.4 M | 264 MB |
    | before, 4MB | 33,674.0 M | 259 MB |
    | after, 1GB | 31,329.2 M (+0.7%) | 269 MB |
    | after, 4MB | 42,629.3 M | 141 MB |

    Before, the aggregates' rows were not bounded. At 4MB about 5,000 instructions go to
    each row spilled. A sixth of them is the reactor's spin while it waits; the rest is the
    runs' sorts and the 50-way merges of rows of two md5 strings.
- Tests: tests/unit/sql_work_mem_test.cpp:
  - "SS4f, ordered aggregates' external sorts against the sorts in memory": string_agg,
    array_agg, json_agg, jsonb_object_agg and DISTINCT with ORDER BY, grouped and not.
    At 64kB they give the rows of 1GB, a spill is made, and none is alive after.
  - "SS4f an aggregate value past 1 GB": the 54000 of each of them.

### 5.3.3 SS4e as built (2026-12-14)

- **The cache** (eval.cpp, `sub_result`). A miss checks the cache's bytes: its keys, and
  about each result's (its set, its rows with NULLs, its scalar's string). Past work_mem it
  empties the cache before it adds the key. `SubCache::running` counts the results being
  made, and a cache with one is not emptied.
- **IN's values past work_mem** (external_sort.hpp, `HashedSpill`). The set's rows so far
  and the rest go to an `ExternalSort` by their hash; `seal()` writes the sorted rows to
  a spill. That changed the design of 5.3 after the first measurement:
  - A probe cost 37,000 to 50,000 instructions with 4 KiB pieces, whose rows were all
    decoded and which began a piece early.
  - Now a piece is about 1 KiB and begins only where the hash changes, so a hash's rows are
    in one piece and a probe reads that piece alone. Only each row's hash is decoded until
    the hash matches.
  - A repeat of the row before is dropped when sealing.
  - A Bloom filter of the hashes (10 bits a value, 7 bits a hash) rejects most misses
    without a read. It is the part that grows with the set: 1.25 bytes a value.
  - IN, NOT IN, row values' IN with NULLs, and `op ANY` / `op ALL` read the spill:
    `in_contains`, and `in_each` for a walk.
- **Probe** (build/release, msql, `instructions:u`, spills in /dev/shm):
  - q2: a correlated scalar subquery over 1,000 keys, 1M rows;
  - q3: `md5 IN` a set of 200,000 strings, 1M probes;
  - q4: `NOT IN` a set of 300,000 integers, 1M probes.

  | | q2 | q3 | q4 |
  |---|---|---|---|
  | before | 3,648 M | 4,695 M | 1,198 M |
  | after, 1GB | 3,640 to 3,658 M | 4,719 M (+0.5%) | 1,232 M (+2.9%) |
  | after, 4MB, spilled | (no spill) | 12,781 M | 9,361 M |

  - At 1GB the extra is about 30 instructions a probe: the helpers and the checks of a set
    being built.
  - Spilled, a probe that the filter passes costs about 16,000 instructions. A quarter of
    them is the reactor's spin and the kernel's reads: the set (some 7 MB) is about the
    session store's cache (`temp_buffers`, 8 MiB).
  - PostgreSQL's plan for a set that does not fit is a subplan scanned for each probe
    (O(N·M)).
- Test: tests/unit/sql_work_mem_test.cpp, "SS4e, subquery caches and IN sets against
  those in memory". It covers:
  - correlated scalar, EXISTS and ARRAY subqueries whose caches pass 64kB;
  - IN, NOT IN with and without a NULL, row values' IN and NOT IN, `= ANY`, `> ALL`, and
    IN as a value.

  At 64kB they give the rows of 1GB. A spill is made exactly for the sets, and none is
  alive after.

### 5.3.4 SS4g as built (2026-12-14)

- exec.cpp: `run_window_chain`, `window_stage`, `window_sort`. `run_window` keeps its rows in
  memory until a third of work_mem, as SS4c does. Without common keys it then starts the
  chain: the rows kept and the rest go to the first function's sort.
- Each function's sort has a budget of work_mem / 3. Two sorts are alive at once: one being
  merged and the next being filled.
- A function computed as the rows stream (`window_streams`):
  - `row_number`, `rank`, `dense_rank`;
  - `lag` whose offset is a constant or a parameter from 0 to 2^20. A queue keeps the last
    offset + 1 values, compacted past twice the offset plus 1,024.
  - aggregates whose frame starts at UNBOUNDED PRECEDING and ends at CURRENT ROW. In ROWS
    mode each row gets its value as it comes. In RANGE and GROUPS mode, and by default with
    ORDER BY, a peer group's rows wait in memory for the group's value.
- Any other function keeps its partition's rows and gives them to `window_values` at the
  partition's end, its values as before.
- Not bounded, as 5.3 says:
  - a partition of such a function (no PARTITION BY: the whole input);
  - a peer group of a running aggregate in RANGE or GROUPS mode.
- Probe (build/release, msql, `instructions:u`, spills in /dev/shm). Three queries:
  - a `row_number` over 1M md5 strings in one partition;
  - a `rank` and a `sum` of two different partitions over 1M rows;
  - a running `sum` and a `lag(a, 3)` in two orders over 500,000 rows.

  | | instructions | peak RSS |
  |---|---|---|
  | before, 1GB | 24,616.8 M | 367 MB |
  | before, 4MB | 24,614.9 M | 367 MB |
  | after, 1GB | 24,618.1 M | 367 MB |
  | after, 4MB | 38,029.6 M (+54%) | 122 MB |

  Spilled, each function's rows go through an external sort of their own (the keys
  evaluated, the rows written to runs and merged). In memory, the node's rows are sorted
  once per function, by an index over them.
- Test: tests/unit/sql_work_mem_test.cpp, "SS4g, windows without a common key against the
  window in memory". At 64kB it compares every function with its result at 1GB:
  - `row_number`, `rank`, `dense_rank`;
  - `lag` with offsets 0, 1, 2, 1,500 and 70,000, and its default;
  - running sums, counts, averages and maxima in ROWS, RANGE and default frames, with
    peer groups of 20,000 rows;
  - `ntile`, `percent_rank`, `cume_dist`, `first_value`, `last_value` over a frame of
    FOLLOWING rows, and `lead`;
  - an ORDER BY over the result;
  - a LIMIT inside the chain.
  SS4c's query without common keys now spills too.

### 5.4 SS5: PostgreSQL's temp.sql again (2026-12-14)

- pgdiff (`--safe`) of PostgreSQL 19's temp.sql against msqld: 98 of 208 units were equal
  after SS2 (TT3 had 107 of 211, an older file).
  - Most of the difference was one cascade. `PREPARE TRANSACTION` was a syntax error, so the
    block stayed aborted, and some 40 units after it failed with 25P02, the `test_temp`
    section among them.
  - In PostgreSQL the command always ends its transaction.
- Now, as PostgreSQL with `max_prepared_transactions = 0`:
  - **`PREPARE TRANSACTION 'id'`** rolls its transaction back and fails:
    - 0A000 "cannot PREPARE a transaction that has operated on temporary objects" when the
      transaction read or wrote a temporary object. That is `Storage::temp_touched()`: a
      read of a session store's container, or its writer begun (PostgreSQL's
      XACT_FLAGS_ACCESSEDTEMPNAMESPACE).
    - Otherwise 55000 "prepared transactions are disabled", with PostgreSQL's hint.
    - Outside a block it is a WARNING (25P01) and ROLLBACK. In an aborted block it is
      ROLLBACK.
  - **`COMMIT PREPARED` and `ROLLBACK PREPARED`**: 42704 (no such transaction), or 25001
    inside a block.
- **`SET temp_buffers`** after the session's store is made: 22023, PostgreSQL's
  check_temp_buffers. The store's cache is sized when the store is made.
- temp.sql now: 138 of 208 equal, 29 refused, 41 different. What differs follows from
  features the engine does not have:
  - DO, foreign keys, domains, functions and operators in pg_temp, partitioned and
    inherited tables, plpgsql, LOCK;
  - the statements of the transactions those features abort.
- Test: tests/pgdiff/inputs/temp_tables.sql has these cases: a read, a write, none, outside
  a block, the PREPARED forms, an aborted block, temp_buffers. 94 of 94 units equal.

## 6. Questions, decided 2026-12-14

1. **The file: named, or unlinked at once.** Unlinked, a crash leaves nothing, as
   `O_TMPFILE` does. But the store must never reopen its path, and its file cannot be
   inspected (datascope). *Decided:* named, removed at the end and by the crash cleanup.
   Its pid in the name makes the cleanup exact.
2. **ROLLBACK TO across temporary writes.** OLTP stores have no savepoints (P0). Refusing
   it on a memory database is a regression from TT. Savepoints of the OLTP store (a nested
   writable snapshot) would remove it for both stores. *Decided:* refuse it (0A000) in SS2, and do OLTP savepoints
   as their own design when msqld needs them.
3. **A spill's container.** Decided first by SS3's measurements: none, files (the container
   cost 21 to 24 times a file's instructions). *Revised by the user (2026-12-14):* a file's
   IO blocks msqld's event loop; the store's goes through io_uring, a fiber waiting. Most
   of SS3's cost was a byte at a time in the batch input (section 7.1), not the store.
   *Decided:* `Vector<UBigInt>` (section 7).

## 7. SS6: spills and cursors in the session store (2026-12-14)

Asked by the user: «Спиллинг в файлы приведет к использованию блокирующего ввода-вывода,
чего мы хотим в event loop избежать. Поэтому для спиллинга нужно просто разработать
специальный легковесный контейнер.» The external algorithms stay as built (W3-W5,
SS4a-c): an operator works in memory up to work_mem and only past it goes to the external
format (sorted runs merged, hash partitions); what changes is where the runs and the
partitions are kept.

### 7.1 Measured

benchmarks/session_spill_bench, 1M rows of 100 bytes (104 MB), cache 8 MiB, build/release,
`instructions:u` of the whole process (the rows' making and parsing included, about 200 M):

| where | before | after the batch input's copies |
|---|---|---|
| O_TMPFILE file | 284.2 M | 284.2 M |
| `Multimap<BigInt, UTinyInt>` (SS3) | 5,870.7 M | 3,509.3 M |
| `Vector<UTinyInt>`, 64 KiB appends | 3,346.9 M | 956.3 M |
| `Vector<UBigInt>`, rows padded to words | | 967.0 M |

The process's setup (ROWS = 0): 7.1 M with a file, 7.6 M with a store. The vector's peak
RSS: 39 MB for the 104 MB written (the cache is 8 MiB), its write 145 ms and read 93 ms
against the file's 60 ms and 16 ms in /dev/shm. `Vector<UBigInt>` and `Vector<UTinyInt>`
cost the same within 1% (the copies are by bytes either way); the words are kept for
their positions and `RowCodec`'s layout.

69% of the vector's instructions were two copies a value at a time:
`BatchDTBuffer<fixed>::append(Span)` (a `push_back` a value) and
`copy_from_databuffer` of the fixed-size packed buffer (a value at a time, the
destination reloaded after each byte's store: about 10 instructions a byte; a
`MemCpyBuffer` was commented out beside it). Both are now one copy. What is left of the
store's about 6.7 instructions a byte: `memmove` (the buffer, the leaf, eviction), XXH3
block seals of evicted blocks, `malloc`, the kernel.

### 7.2 The container of a spill

An operator's spill needs only: append at the end; read linearly from a position (a hash
partition from its start, a sorted run from its start, a recursive CTE's iteration from
`from` to `to`); drop as a whole. A `Vector<UBigInt>` gives that, its branches' sums the
seek by position; it is walked once per seek, then `next_chunk()`.

- `SpillFile::create()`: a `Vector<UBigInt>` in the session store's open writable
  snapshot, never committed.
- `append`: 64 KiB of words buffered, then `append(Span<const uint64_t>)`.
- An offset is a position in words. `RowCodec`'s rows are words already: a row's header
  word gives its length, a string's bytes are padded to the word.
- `SpillReader(f, from, to)`: `seek_entry(from)` and the leaves' `value` columns, a row
  decoded in place, one across two leaves through a copy.
- `reset()`: the container removed; its young blocks are freed without a consistency
  point (O7).
- The blocks are in the session store's cache (`temp_buffers`); past it the dirty blocks
  of the uncommitted snapshot are evicted, written through the reactor's io_uring (the
  session's fiber waits). No barriers (SS-L5).
- **SS-L6.** No spill container outlives its operator: none is left at a statement's end,
  an error's or a cancellation's (the snapshot's rollback); the temporary relations' commit
  and rollback find none.

### 7.3 Cursors

- **NO SCROLL**: a fiber runs the plan (`run(plan, sink)`) into a bounded queue of batches;
  a `FETCH` or `step()` takes a batch and wakes it. No materialization; an error raised on
  the FETCH that reaches it, as PostgreSQL's. `CLOSE`, the transaction's end or a cancel
  stop it through `poll_interrupt`.
- **SCROLL, and a cursor declared neither way** (PostgreSQL lets such a cursor go back when
  its plan can): the same fiber, the rows given appended to a heap table of the session
  store (`Multimap<RowId, UTinyInt>`: never deleted, a row's RID is its number), so
  `ABSOLUTE`, `PRIOR` and `RELATIVE` read what was given and forward reads take more from
  the fiber. If that proves costly, the default becomes forward-only (55000 on going back).
- **WITH HOLD**: at COMMIT the rest is taken from the fiber into the heap table, as
  PostgreSQL materializes then; the table lives until CLOSE or the session's end.
- **Insensitive.** A cursor sees the data of its DECLARE. The database's read snapshot is
  held by the fiber. A temporary relation is read from the session store's writer snapshot,
  which changes: before a statement writes a temporary relation that a live cursor reads,
  the cursor's rest is taken into its spill (SS-L7: a FETCH after such a write gives the
  rows of the DECLARE).
- The engine is embedded only where a reactor runs (decided by the user, 2026-12-14: «у нас
  встраивание только туда, где реактор сможет работать»): the producer is a fiber of the
  session's reactor thread, msqld's or the embedding application's. There is no path
  without a reactor.

### 7.3.1 SS6b as built (2026-12-14)

- `SpillFile` keeps its interface: `create(Storage*)` asks `Storage::create_spill()` for a
  `SpillCtr`, a `Vector<UBigInt>` (container numbers from the session store's counter)
  of the session store's writer. The writer is begun by `tbegin()`, which counts no
  temporary write: a `ROLLBACK TO` past a spill is not refused. A statement outside a
  transaction that only read rolls the writer back at its end (`drop_branch`); in a
  transaction the writer commits or rolls back with it, the spills gone by then.
- A row (`[u32 size][the row]`) is padded to a word; offsets stay bytes, multiples of 8.
  `flush()` appends the 64 KiB buffer as words. `SpillReader` opens a cursor at its first
  read (`seek_entry`, then a leaf's `value` column at a time) and copies the pieces into
  its buffer: the zero-copy read of a row inside a leaf is left for later.
- `~SpillVector` drops the container while its writer is the session's and active (an
  ended writer's rollback removed it). `Database::spills_made()` and `spills_alive()`
  count them (SS-L6: none between statements; the tests check it after every query,
  error and stop).
- A directory the session store cannot be made in is 58030 (or 53100), naming it and
  `--temp-dir` (X-R1's message, moved from the files).
- The files' code is gone (`O_TMPFILE`, `pwrite`, `pread`).
- **Costs** (build/release, msql at the default 4MB, `instructions:u`: an `ORDER BY` of
  1M md5 strings, a `GROUP BY` of 500,000 groups over 1.5M rows, a join of 1M against
  1M): files 29,490.7 M, 4.65 s, peak RSS 92 MB; the session store 30,467.6 M (+3.3%),
  5.24 s, 116 MB (its cache, `temp_buffers`, 8 MiB, and the store's).
- Found by msqld's `top_n` (a sort of 3M `md5` strings at 4MB timed out at 20 s under a
  full ctest's load): `md5_hex` wrote its digits with a `std::format` a byte, a quarter to a
  third of that query's instructions. By a table now: msql's query 66,702 M → 26,570 M
  instructions, 11.7 s → 5.85 s.
- **Test** (tests/msqld/session_store_test.py, SS6): msqld under strace, a sort and an
  aggregate spilled at 64kB give the rows of 1GB; no `O_TMPFILE`, no `pwrite`/`pread` on
  the temporary directory's files.
- **Open (found 2026-12-14 by msqld.protocol_threads).** A thread's first spill costs about
  36 MiB of peak RSS that stays, reused by that thread's later spills (a sort of 3M md5
  rows at 4MB: +36 MiB on a cold thread, +0 to 1 MiB after, any session). Page faults put it
  in the session store's writer: its maps of written and queued blocks, the blocks' aligned
  allocations, the cache. With `--threads N` a server pays it on each thread its sessions
  spill on. msqld's W3 bound went from 32 to 48 MiB; making the writer's per-block state
  smaller (or shared per thread) is to do.
- **Measured again (2026-12-14, after SS4).** The extra is not fixed per thread: it grows
  with the blocks the spills keep alive.
  - A sort's peak RSS at 4MB (msql, build/release): 3M md5 rows 114 MB, 10M 219 MB (msql
    alone 76 MB). That is the same with the store on /tmp as on /dev/shm.
  - Page faults (`perf record -e page-faults`, 10M rows) put 80% of them in two hash maps
    of the writer (swmr_store_writable_snapshot_base.hpp):
    - `written_`: a block the cache wrote back, its seal, for M1 and the reload check;
    - `queue_refs_`: a block born in the snapshot, its references.
  - At the peak some 210,000 blocks of 4 KiB are alive (the runs, 560 MB at 93% a leaf,
    and a 64-way merge's output). Both maps reach 2^20 buckets: ska's maximal load is 0.5,
    an entry is 40 and 24 bytes, and a rehash holds the old table and the new. That comes
    to about 5% of the spill alive.
- **Fixed:** `remove_block` drops the block's `written_` record. Before, the map kept one
  for every block the writer ever wrote: 335,000 at the peak, against 208,000 now.
  - The peak RSS did not change; the buckets still double past 2^19 during the merge.
  - The cost is a check of an empty map per removed block. Measured: a temporary table's
    100 rounds of 5,000 rows inserted and deleted take 32.61 to 32.67 G before and 32.66 to
    32.68 G after. The sort spilled takes 13.70 to 13.79 G before and 13.72 to 14.12 G after,
    inside the reactor spin's spread.
- **Tried and dropped:** a run per spill, the merged runs dropped. Neither the RSS nor the
  file (1.39 GB) changed.
- **Done (2026-12-15, docs/writer-block-state.md):** the writer's per-block state by
  position in CowLite. The 10M sort's peak RSS 216 → 122 MB (build/release), instructions
  unchanged. What follows was the open item.
- **Was open:** the writer's per-block state for blocks born and freed in one long snapshot.
  - CowLite's IDs are positions, so a dense map by position (a bit born, a small delta, a
    seal only for blocks written back) would cost bytes a block, not 64.
  - Or the session store's spills might make no seal records: they are never committed and
    never sealed.
  - This is a change to the store and needs a design of its own.

### 7.3.2 SS6c design: a query's rows from a fiber (2026-12-14)

Now `step()` runs the whole query at its first call into `Prepared::rows`, and a DECLARE
runs its query into `Cursor::rows`: both keep every row in memory.

- **The producer.** A query read by `step()`, a DECLAREd cursor and msqld's Execute with a
  row limit run in a fiber of the session's thread: `run(plan, ctx, sink)`, the sink putting
  rows into a batch (256 rows or 64 KiB) and, when it is full, waking the consumer and
  waiting. `step()` and FETCH take rows from the batch, and wake the producer when it is
  empty. The session runs on a reactor thread (embedded too, see 7.3), its fibers on that
  thread's scheduler.
- **The statement's state** (its `Ctx`, the snapshot read, the text pool, the statement's
  bounds) lives with the producer, not on `execute()`'s stack; `end_statement` runs when the
  producer ends: its last row given, stopped (`Statement::reset()`, CLOSE, the
  transaction's end: the sink returns false, a stop and not an error), or failed (the error
  given to the `step()` or FETCH that reaches it, as PostgreSQL's).
- **SS-L8, one producer suspended a session.** Before any other statement of the session
  runs (any but FETCH, MOVE and CLOSE of the cursor it serves, and `step()` or `stream()`
  of its own statement), a suspended producer is drained: the rest of its rows taken into
  its result (memory up to work_mem, then a spill, SS6d). So a producer never sees the
  session's later statements: its snapshot, its writer's state and the engine's
  per-statement state are its own while it is suspended, and a cursor is insensitive
  (SS-L7) without a check of the relations it reads.
- **Cursors.** DECLARE plans and starts nothing; the first FETCH starts the producer
  (PostgreSQL's: a cursor's query runs as it is fetched, its errors at the FETCH). A NO
  SCROLL cursor keeps nothing given; SCROLL and the default keep the rows given (SS6d: in a
  heap table) for going back. WITH HOLD at COMMIT: drained. WITHOUT HOLD at the
  transaction's end: stopped.
- **Costs** to measure: a row through the batch (the handoff once a batch, two fiber
  switches); the embedded probe of `step()` over 1M rows before and after; peak RSS of a
  `step()` loop over 10M rows (bounded by a batch, was the whole result).

### 7.3.3 SS6c as built (2026-12-14)

- **The producer** (dsl-engine/sql/lib/database.cpp, `Producer`): `step()` of a SELECT,
  EXPLAIN or SHOW starts a fiber (8 MiB stack, as msqld's sessions) that runs the statement
  through `execute()`; `execute_statement` puts each row into the producer's batch and, at
  256 rows (or 64 KiB, checked every 16 rows), hands over: the statement set aside
  (`StackSuspend`), the consumer woken, the producer waiting until the batch is taken, drained
  or stopped. `step()` takes rows from the batch. Rows taken are dropped a `Rows` document at a
  time (`drop_before`; the numbers go on and restart at 2^30), not the batch made anew: a new
  `Rows` each time cost ~100 instructions a row. msqld's Execute with `max_rows` steps, so
  a suspended portal is a suspended producer. `exec()` streams into a sink that keeps
  nothing (no fiber).
- **W3 across fibers.** A writer's mutations are its owner fiber's (docs/write-transactions.md).
  The producer's statement may begin or use the transaction's writer (nextval) or the session
  store's (a spill), and the session's fiber uses them after. The internal handle got
  `store::internal::adopt(writer)` (`WriterAccess::adopt`, `adopt_writer()`: SWMR/OLTP take the
  writer lock over, as ST1's commit on another fiber does; the memory store sets the history
  node's owner; LMDB, whose writer is the thread's, has nothing to do).
  `Storage::adopt_writers()` hands the session's writers, and the fiber recorded for the branch's
  writer (a session of the same fiber waiting for it is 40P01, not a wait for ever), to the
  fiber that goes on: the producer at its start and after each hand-over, the session after
  each wait for it. The two never run the statement's work at once.
- **SS-L8.** `execute()` of another statement, and the start of another producer, drain the
  session's suspended producer first: its rows into its batch (memory: the bound by work_mem
  and a spill are SS6d's). It is stopped instead (its run ended as by a LIMIT, not an error)
  where its rows will not be read: CLOSE of its cursor, ROLLBACK, COMMIT of a WITHOUT HOLD
  cursor. `Statement::reset()` and a `Statement` dropped stop it; `Database::close()` drains it.
- **Cursors.** DECLARE binds its query as a statement of its own (`Cursor::source`, with the
  DECLARE's parameters) and starts its producer when the DECLARE ends, outside the store's
  statements, waiting for its first batch: the snapshot is the DECLARE's (SS-L7), and an error
  of the query is kept for the FETCH that reaches it (PostgreSQL's). FETCH and MOVE of that
  cursor run apart from the store's statements (the producer's is open): they take rows up to
  the position they reach (`cursor_needs`) and move. A NO SCROLL cursor drops the rows it
  gave (`Cursor::base`); SCROLL and the default keep them in memory (SS6d: a heap table).
  Deviation: the query's error happens when its rows are made; if that is a drain before
  another statement in the transaction, that statement gets 25P02 (PostgreSQL's would run,
  the FETCH fail).
- **Costs** (build/dev, `perf stat -e instructions:u`):
  - `sql streaming: cost probe`, `step()` over 1M rows of `(int, text)`: 14,904.3 M before,
    15,047.6 M after (+143 a row, +1.0%; the handover, two fiber switches and the writers'
    adoption a batch, about 25 a row by the profile, the rest the extra sink calls);
    `stream()` 14,072.6 M, 1150 a row below `step()`;
  - `SS6c: memory probe` (hidden; tests/unit/sql_producer_test.cpp), 10M rows of
    `(bigint, md5 text)` read by `step()`: peak RSS 925 MB before, 80 MB after; 7.0 s and
    6.7 s.
- Tests: tests/unit/sql_producer_test.cpp (`[producer]`): rows stepped equal rows streamed;
  a query without end read in part, reset, dropped; an error after rows; SS-L8; the writers
  of both stores after a producer's nextval and spills (memory and OLTP); cursors (NO SCROLL
  over a query without end, SS-L7, SCROLL moves, WITH HOLD drained at COMMIT, the error at
  FETCH, then 25P02).

### 7.3.4 SS6d design: where a cursor's rows live (2026-12-14, accepted)

A SCROLL cursor's rows given, a WITH HOLD cursor's rest at COMMIT and a statement's rows
drained by SS-L8 outlive the statement, and the first two outlive the transaction. The
session store's writer cannot hold them: it is the SQL transaction's (committed with the
temporary relations' changes, rolled back at an autocommit read's end), and a store has one
writer, so they cannot be committed apart from it.

- **The results store.** A second OLTP store of the session, made at its first need in the
  same directory (`<temp-dir>/memoria-session-<pid>-<n>.results`, removed as the session
  store's is), its writer begun once and never committed: nothing of it is durable or seen
  by anyone else, as a spill's. Its containers are created and dropped in that writer; its
  dirty blocks go to its file as the cache evicts them (as an uncommitted spill's do).
- **A cursor's heap table**: `Multimap<BigInt, UTinyInt>` in the results store, a row's key
  its position (the user's choice, 2026-12-14). FETCH reads a position by its key: ABSOLUTE,
  PRIOR, RELATIVE and BACKWARD take what was given without a scan. Rows are appended in
  batches of the producer's batch. Memory: the rows FETCH has not taken yet, a batch.
- **A drained statement's rows** (SS-L8): into the same kind of table, read back in order.
  Bounded: memory up to work_mem (the batch), then the table.
- **Ends**: CLOSE, the transaction's end for a WITHOUT HOLD cursor, `reset()` or the
  statement's end drop its table in the results store's writer (no commit). The session's
  end removes the file.
- **Costs** to measure: a row into the table and back (the Multimap's ~40 instructions a
  byte measured in SS3, against the spill's Vector); a SCROLL cursor's FETCH ABSOLUTE.

### 7.3.5 SS6d as built (2026-12-14)

- **The results store** (storage.cpp, `ResultsStore`): one a thread of the session (msqld
  runs a session's statements on its thread and on the home one; a store is one thread's),
  made at the first table, `msql-session-<pid>-<n>.results.mma` (a dead process's removed
  as the session store's), cache 4 MiB, no sync, its writer begun at once and never
  committed; rolled back, closed and removed with the session. `Storage::adopt_writers()`
  hands its writer over as the others'.
- **`RowTable`** (engine.hpp): `HeapTable`, a `Multimap<RowId, UTinyInt>` of the results
  store; rows appended by `append_rows`, 256 an input part; read by `read(rid)` or `scan(from)`
  (one walk for consecutive rows: a FETCH ALL by point reads cost 26,700 instructions a row);
  dropped in the writer with the object. A row is RowCodec's bytes.
- **A SCROLL cursor**: the rows FETCH takes go to `Cursor::rows`; past work_mem (checked
  every 256 rows) they move to its table and `base` moves past them. FETCH reads positions
  below `base` from the table by one scan of their range.
- **A drained query** (SS-L8): past work_mem (checked every 64 rows) the batch's rows not
  taken move to the producer's table; `step()` reads the table first, 256 rows a scan, then
  the batch. A WITH HOLD cursor drained at COMMIT goes the same way, then into its own rows
  as FETCH takes them.
- **msqld**: a session's suspended query is settled on its thread before the session's
  statements run on another: with a portal open, drained (its rows read on that thread
  later), else a statement's stopped and a cursor's drained.
- **Costs** (`SS6d: cost probe`, hidden, tests/unit/sql_producer_test.cpp; a SCROLL cursor
  over 1M rows of `(bigint, md5 text)`, MOVE FORWARD ALL then 10,000 FETCH ABSOLUTE;
  build/dev, `perf stat -e instructions:u`):

| work_mem | instructions | peak RSS | time |
|---|---|---|---|
| 1GB (in memory) | 5,764.3 M | 230 MB | 0.59 s |
| 4MB (its table) | 9,393.4 M | 113 MB | 1.00 s |

  About 3,600 instructions a row more (a row of ~60 bytes: the Multimap's ~43 a byte of
  SS3, 7.1). A `Vector<UBigInt>` with positions kept would cost a quarter of it; the heap
  table is the user's choice (RIDs by number, a reader without an index).
- Tests (`[producer]`): a SCROLL cursor's 20,000 rows at 64kB (FETCH ALL, ABSOLUTE,
  PRIOR, RELATIVE, BACKWARD ALL; its table dropped at CLOSE); a WITH HOLD cursor drained
  past work_mem at COMMIT, read after the table's rows were deleted; a query drained past
  work_mem by another statement, all its rows after; valgrind clean.

### 7.3.6 SS6d: a recursive CTE's iterations (2026-12-14)

- `PK::recursive` (exec.cpp) keeps two steps: the rows the previous iteration added (read by
  the worktable scan) and the rows this one adds. A step's rows past work_mem (checked every
  256 rows) go to a spill (`SpillFile`, a `Vector<UBigInt>` of the session store, SS6b), the
  rest of the step appended there; the worktable scan reads a spill through `SpillReader`
  (a scan again for each rescan). PostgreSQL's worktable is a tuplestore, spilled the same
  way. UNION's rows seen stay in a `RowSet` in memory, as PostgreSQL's hash table does
  (bounding it is not done there either).
- Test: `sql work_mem: SS6d, a recursive CTE's iterations against the iterations in memory`
  (UNION ALL and UNION, rows equal at 64kB and 1GB, spills made, none alive after).
- Costs (`sql work_mem: SS6d recursive cost probe`, hidden; five iterations of 200,000 rows
  of `(bigint, md5 text)`): 1GB 5,595.5 M instructions, 121 MB peak RSS, 0.48 s; 4MB
  6,201.7 M (+10.8%), 108 MB, 0.62 s. Two iterations' rows (~16 MB each) were all that
  memory held; the rest of the peak is the session store's writer (7.3.1's open item).

### 7.3.7 SS6e design: the embedded entry points on a reactor (2026-12-14)

Status: design, decisions taken at the forks by the plan (the user's «на развилках
действуй по своей рекомендации»); reviewable.

The C API (and through it Python, Node and Java) and msql's local mode run the engine on
the caller's thread, which is no reactor: store I/O are that thread's system calls, the
producer's fibers (SS6c) run on a scheduler of no event loop, and a write transaction is
bound to the application thread that began it. SS6e gives them a reactor.

- **E1. The runtime.** `sql::embedded` (dsl-engine/sql/lib/embedded.cpp): a process's
  reactors, started at the first database opened through an entry point and kept until
  the process exits (an `atexit` handler stops and joins them; handles not closed then are
  left, as before). Every reactor has its own thread (cpu 0 too: the application's main
  thread is the application's). Their number: `MSQL_REACTORS`, default
  `min(4, hardware_concurrency)`; the idle ones sleep in epoll after `idle-spin`. The CPU
  heaps are started as msqld's, without a limit. A process forked after the runtime started
  cannot use it (its threads are not in the child): an entry point there fails with
  `MSQL_MISUSE` (SQLite's rule for connections across `fork`).
  Alternative not taken: the caller's thread made a reactor for the length of a call (no
  thread hop, but a database then is one application thread's, the binding's threads
  could not share it, and completions wait between calls).
- **E2. A database's home.** At open a database gets a home reactor (round robin); every
  call on it and its statements runs there, in a fiber, and the calling thread waits on a
  futex for its end. The application's threads may take turns on a database (the
  bindings' locks stay: one call at a time); a write transaction is no longer one
  application thread's (its writer is the home's). Getters of a row (`msql_column_*`), of
  errors and of counts read the caller's copy and do not go to the reactor.
- **E3. Rows by batches.** A hop costs a few microseconds; one per row would be the cost
  of the walk itself. `msql_step` on an empty buffer goes to the home, which steps the
  statement up to 256 rows or 64 KiB into the statement's caller-side `Rows` (values and
  their strings copied); the next steps read the buffer. The engine runs ahead of the
  caller by that much, as SS6c's producer does already (rows are not side effects; a
  statement's error after k rows comes at step k + 1, as now). A statement whose rows the
  caller abandons (`reset`, `finalize`, another statement) loses its buffer.
- **E4. Callbacks on the caller's thread.** A COPY's stream callbacks are the
  application's (Python's need the GIL, Node's its isolate): the fiber hands the call to
  the waiting caller, which runs it and wakes the fiber by a message to the home.
- **E5. msql's local mode** uses the same runtime: its `Embedded` connection's calls go to
  the home of its database; the shell stays an ordinary program (the line editor's reads,
  its signals).
- **E6.** `sql::Database` used directly (the unit tests, programs of the library's own)
  keeps working where it is: the entry points above are what the decision of 7.3 binds.
- **Costs** to state: a point query (`bind`, `step`, `reset`) and a scan of 1M rows
  through the C API, before and after: `perf stat -e instructions:u` (all threads) and
  time.
- **Tests.** The C API's and the bindings' suites run on the runtime as they are; new:
  a database used from two application threads in turns, a transaction begun on one and
  committed on the other; a COPY stream's callback runs on the caller's thread; rows of a
  scan past one batch equal to the rows of the engine; `fork` refused.

### 7.3.8 SS6e as built (2026-12-14)

- `sql::embedded` (dsl-engine/sql/embedded, the library `MemoriaSqlEmbedded`, linked by
  libmsql and msql): `place()`, `run(home, fn)`, `Call::on_caller(fn)`. The reactors are an
  `Application` made without a command line (`Application::Settings`), every reactor on a
  thread of its own (`start_engines(true)`), stopped at exit (`Application::stop()`). A host
  that is a reactor application already is used as it is (`Application::current()`): a
  call from one of its fibers runs in place on its CPU, or on the home by `run_at`.
- A call's fiber is new each time: the session's writers are adopted at its start
  (`Database::adopt()`, `Statement::adopt()`, W3), as SS6c's producer does.
- The C API: `msql_open` places the database; `exec`, `prepare`, `checkpoint`, `close`,
  `step`, `reset`, `finalize` run on the home; `bind` and `clear_bindings` on the caller's
  thread (a parameter's conversion reads no store); the getters read the caller's copies
  (`capture()` at the end of a call: columns, parameters, tag, changes, notices, COPY, the
  session's extra_float_digits for the texts the caller makes). `step` takes up to 256
  rows or 64 KiB into a `Rows` of the caller; a reset drops it (the next run may be planned
  anew). The COPY streams' callbacks run on the caller's thread.
- msql's local mode: `Embedded`'s calls on the home; the result sets go to the shell by
  `on_caller`, as COPY's stdin and stdout.
- A write transaction is no longer one application thread's (docs/sql-capi-design.md,
  "Threads", updated).
- Valgrind cannot run the entry points now (the CPU heaps reserve 64 GiB of address space a
  reactor); the ASan build runs them (the system allocator): the C API's suite clean.
- **Costs** (`capi: SS6e cost probe` against its twin `SS6e cost probe direct`, build/dev,
  `perf stat -e instructions:u,task-clock` over all threads):

| probe | direct (the old path) | C API on the reactor |
|---|---|---|
| point: 100,000 bind, step, reset | 7,791.7 M, CPU 2.67 s, 2.71 s | 15,596.0 M, CPU 2.93 s, 1.81 s |
| scan: 1M rows | 6,177.9 M, 0.50 s | 7,962.1 M, CPU 0.69 s, 0.62 s |

  The point probe's extra instructions are mostly the home's idle spin (200 us after each
  call, the reactor's default) and the caller's wait: CPU time +10%, and the time to the
  end is shorter (the home's allocations come from its CPU heap). The scan's +1,800 a row
  are the batch's copy and the hop per 256 rows.
- Tests: `capi: SS6e, ...` (a transaction begun on one thread and committed on another;
  rows past a batch, an error after 299 rows, a reset in a batch, extra_float_digits; COPY
  callbacks on the caller's thread and a call from one refused with 55000; a forked child
  refused with MSQL_MISUSE); the bindings' suites and msql's run on the reactors as they are.

### 7.4 Stages

| stage | content |
|---|---|
| SS6a | the batch input's copies at once; `Vector<UBigInt>` instantiated; measured (7.1) |
| SS6b | `SpillFile` and `SpillReader` over a `Vector<UBigInt>` of the session store; files gone; SS-L6; costs against the files' |
| SS6c | forward-only cursors and `step()` as fibers with a queue (done, 7.3.3) |
| SS6d | SCROLL and WITH HOLD cursors in heap tables; SS-L7 (done, 7.3.5); the rest of SS4 (recursive CTE log) on the same spills (done, 7.3.6) |
| SS6e (done, 7.3.8) | the embedded entry points that run without a reactor today (msql's local mode, the C API and its Python, Node and Java packages: their store IO is a thread's system calls) put on one, as msqld's sessions are |
| SS7 (done, 8.6) | a session on several threads: spills in the results store of the thread (8) |


## 8. SS7: a session on several threads (2026-12-14)

Status: design, accepted by the user 2026-12-14 («нам нужно поддерживать такое
поведение»).

### 8.1 What a session is, and what it is here

A session (JDBC's `Connection`, ODBC's `HDBC`) is the server's state of one connection:
its transaction, settings, temporary relations, prepared statements, cursors, LISTEN. Its
requests come one at a time (the wire protocols are sequential); the clients' threads
take turns on it (JDBC's objects are thread safe by serializing, a pool lends a
connection to one thread at a time). Which server worker serves a request is the
server's choice:
- PostgreSQL: one backend process a session, its state that process's memory.
- Oracle's shared server: a call of a session goes to any shared server process; the
  session's state (UGA) is in shared memory so that any of them can take it.
- PostgreSQL's parallel query: a plan's part on workers; a query touching temporary
  tables is parallel restricted (temp buffers are the leader's memory).

msqld with `--threads N` is the shared server's case: a session's portable messages (no
transaction, no temporary schema: `Database::portable()`) run on its own thread, the rest
on the database's home thread (P3.2), and with `--rebalance` reads on any thread (P5d).
The embedded entry points keep a database on one reactor (SS6e); `sql::Database` used
directly is one thread's at a time.

### 8.2 The defect

7's premise «only its session reads it, on the session's thread» holds for one thread
only. The session store is one thread's (an OLTP store: its fibers' scheduler, its
io_uring), made on the thread that first needs it, and a spill made it: a spilled SELECT
on the session's own thread, then a spilled INSERT … SELECT or a CREATE TEMP TABLE on the
home thread used the store of another thread. build/dev: `memoria::fibers: primitive used
from two schedulers` (abort); build/release: undefined behaviour. The results stores
(SS6d) were made a thread's for this reason already.

### 8.3 The rule

**A store of a session is used on the thread that made it only.** What a session keeps is
of two kinds:
- **State bound to the session's thread, which keeps the session there** (PostgreSQL's
  parallel restriction): the temporary relations, in the session store. A session with
  them is not portable; it runs on the home thread. The session store is made only by a
  temporary relation (`twriter`), so on the home thread always.
- **State of a statement, which needs no thread of its own**: spills (they live within a
  statement, or a cursor's producer, which is settled on its thread before the session's
  next message runs elsewhere, SS6d). They go to the store of the thread the statement
  runs on: the session's results store of that thread (SS6d), whose writer is begun once
  and never committed, as a spill wants. A spill is a container of that writer, dropped
  with the spill.

Consequences:
- The session store holds temporary relations only. `spills_alive()` and `spills_made()`
  count the results stores' spills.
- The results store's cache is `temp_buffers` (as the session store's, 8MB by default, at
  least 1MB) instead of 4 MiB: SS4's costs were measured with the spills under
  `temp_buffers`.
- `SET temp_buffers` stays refused after the session store is made (a temporary relation
  was used, PostgreSQL's rule); after a spill it is accepted and applies to the results
  stores made later.
- A spill no longer begins the session store's transaction writer: a read-only
  transaction's spill does not count as a temporary write (`temp_touched` was not set by
  spills before either).
- The session's end: every results store is closed on its own thread. msqld ends an
  OLTP database's session on its own thread and a memory database's on the home one; the
  results stores of the session's other threads are closed there first by a hop
  (`Database::close_thread_results()`). `sql::Database` and the embedded runtime have one
  thread a session and need nothing.

### 8.4 Not now: one session's requests concurrently

A concurrent session (several of its requests running at once, as fibers of one thread)
is wanted by the user for HRPC, not pgwire (whose requests are sequential). It is a
design of its own: the transaction's writer and snapshot shared by the requests' fibers,
their order, the cursors'. 8.3's rule (a store a thread's, its fibers may share it) does
not stand in its way.

### 8.5 Tests

- msqld `--threads 4` (tests/msqld): sessions on threads other than the home one: a
  spilled SELECT, then a spilled INSERT … SELECT, a CREATE TEMP TABLE and a spilled read of
  it, a spilled SELECT again; the session's end; the server alive and the session files
  removed.
- The unit tests of spills (SS4, SS6) pass as they are; the SS6b count of spills alive
  read from the results stores.
- Costs: the SS4f sort and the SS4e probes, before and after (the cache changed from the
  session store's to the results store's, both `temp_buffers`).

### 8.6 SS7 as built (2026-12-15)

- storage.cpp: `results_store()` makes the calling thread's results store (cache
  `temp_cache()`, temp_buffers as the session store's); `create_spill()` and
  `create_row_table()` use it; `SpillVector` is a container of its writer, dropped with the
  spill; `spills_alive()` and `spills_made()` sum the results stores. A store that failed
  to be made leaves no entry (the X-R1 test crashed on an empty one). The session store
  holds temporary relations only and is made by them only.
- msqld (`Session::run`'s end): `close_thread_results()` on every thread the session's
  statements ran on but the one it ends on (its own, home, and P5d's).
- Test: tests/msqld/session_store_test.py, SS7: four sessions of `--threads 4` (at least one
  off the home thread), each a spilled read, a spilled INSERT … SELECT, a transaction, a
  temporary table and its spilled read, DISCARD TEMP, a spilled read again; msqld alive,
  every file removed. Before the change msqld aborted at the INSERT; with the spills moved
  but the stores closed on the wrong thread, at the session's end.
- Found on the way: the test's SS6 part killed strace and left the msqld it traced running
  (an orphan a ctest run, 17 found); the server's children are killed first now.
- Costs (build/release msql, `instructions:u` and peak RSS, two runs each, before / after):

| probe (4MB) | before | after |
|---|---|---|
| SS4f sort | 13,684-13,687 M, 99 MB | 13,664-13,684 M, 99 MB |
| SS4f ordered aggregates | 43,916-43,994 M, 140 MB | 43,974-43,977 M, 139 MB |
| SS4e subqueries and IN | 26,946-27,574 M, 104 MB | 25,553-26,593 M, 105 MB |
| SS4d block nested loop | 35,695-35,807 M, 95 MB | 35,687-35,765 M, 96 MB |
