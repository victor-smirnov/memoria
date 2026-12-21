# Series 10: adversarial review of the session store

Status: done 2026-12-15, started 2026-12-15 (the user: «давай серию adversarial ревью
сессионного стора»). Rounds T-R1 to T-R10 over docs/session-store-design.md (SS1–SS7),
docs/sql-work-mem.md (W1–W5) and what they rest on. Each round tries to break what one
part promises, through its laws, its inputs, its failures and its concurrency; it fixes
what breaks, with a test, and logs what held.

## Plan

| round | focus |
|---|---|
| T-R1 | temporary relations against transactions: both stores' commit and rollback, ON COMMIT, DISCARD, errors mid-statement, READ ONLY, savepoints, PREPARE TRANSACTION |
| T-R2 | a session on several threads: msqld `--threads`, `--rebalance`, suspended portals, WITH HOLD cursors, cancel and terminate during a spill |
| T-R3 | spills that fail: a full file system, the directory gone, store errors; their codes and the session after them |
| T-R4 | cursors and producers as fibers: interleaved FETCH, a cursor's relation dropped, CLOSE and errors mid-producer, nested cursors |
| T-R5 | the embedded entry points: the C API from several threads, the bindings, `fork`, spills and temporary tables through them |
| T-R6 | the external algorithms on hostile data: equal keys, NULLs, rows larger than a piece, hash collisions, collations |
| T-R7 | spilled operators against those in memory, by generated queries (64kB against 1GB) |
| T-R8 | crashes and files: kill -9 mid-spill, cleanup, PID reuse, processes sharing a directory |
| T-R9 | msqld with temporary tables and spills on threads under TSan |
| T-R10 | resources over a long session and many sessions: files, descriptors, memory between statements; the suite under ASan |

## T-R1. Temporary relations against transactions

Compared with PostgreSQL 19 by pgdiff (memory store) and run again on an OLTP store with
the same transcript.

- **Defect 1:** the session's first temporary relation made in a block that was rolled
  back could not be made again: `The container is read-only`, and every later statement
  on it failed with 42P01. At the ROLLBACK the catalog is read again; a new database's
  object keeps no OID counter, so the counter read differed from the one written, and the
  next statement that changed the catalog (`assign_keys`) wrote it to the database's
  objects. A statement of temporary relations only has no writer of the database.
  **Fix:** the counter is written only when the database is written; temporary relations
  take their OIDs from the session's range, not from it. Test `session store T-R1`
  (memory and OLTP; it fails without the fix), pgdiff `temp_transactions.sql`.
- **Defect 2:** `DROP TABLE | VIEW | INDEX | SEQUENCE [IF EXISTS] s.x` of a relation not
  there named it `s.x`, and of a schema not there named the relation, not the schema.
  **Fix:** PostgreSQL's messages: the relation's name alone, or `schema "s" does not
  exist` (3F000), `pg_temp` being there once the session has its temporary schema. pgdiff
  `drop_missing.sql`.
- Held (pgdiff `temp_transactions.sql`, 138 of 139 units equal; `temp_savepoints.sql`, 82
  of 82):
  - creation, writes, DDL (ADD COLUMN, TRUNCATE, DROP, CREATE INDEX, RENAME) rolled back
    and committed; an error in the middle of a statement and of a block; a block of both
    stores whose regular write fails at COMMIT;
  - ON COMMIT DELETE ROWS and DROP, with keys, with errors in the block;
  - READ ONLY blocks writing temporary relations (and refusing regular ones);
  - shadowing of a regular relation, `pg_temp` first and last in the search path;
  - temporary views, a regular view over a temporary table made temporary, DROP CASCADE;
  - a WITH HOLD cursor over a temporary table dropped after COMMIT;
  - DISCARD TEMP and ALL inside and outside blocks;
  - savepoints not crossing temporary writes, RELEASE, ROLLBACK TO after an error;
  - 300 temporary tables made, dropped and rolled back in one block;
  - 100,000 rows written, updated and rolled back in a block at work_mem 64kB.
  - The one difference: a serial's values after a rollback are given again (a sequence's
    state is the snapshot's, docs/sql-sequences-design.md, S2), listed in the expected
    differences.
- Not the session store's, left: tables of no columns, UNLOGGED and SET LOGGED.

## T-R2. A session on several threads

msqld `--threads 4 --rebalance true`, an OLTP database, `work_mem` 64kB. No defect found
(SS7, just before the series, was this round's first: a spill on the session's thread
then a temporary table at home aborted msqld).

- Held:
  - **Spilled reads moved by P5d.** The sessions of the busiest thread spilling in a loop
    under a skewed load: 110 moves in three rounds, each session's spills on all four
    threads, every result right; the sessions' ends closed each thread's results store
    on it, and every file went.
  - **A suspended portal that spilled on the session's thread**, a spilled INSERT at home
    between its Executes (the portal drained on its thread first, SS6d): its 50,000 rows
    whole and in order, four times, then a temporary table and its spilled read.
  - **Cancel, pg_terminate_backend and statement_timeout in the middle of a spill**
    (1.5M rows sorted): 57014, the session spills again with the right result; a
    terminated session's files go.
  - **Portals left suspended** (Flush, then the socket closed, half of them shut down
    first) by sessions with no transaction, in a block, with a temporary table: the
    server goes on, the files go.
  - **Sixteen sessions for 20 s**, each in turn a spilled read, a spilled INSERT, a
    temporary table made, its spilled read, DISCARD TEMP, a spilled read in a block:
    every result right, no file left.
- Test: tests/msqld/session_store_test.py, T-R2 (the moved spills, the three
  interruptions, the abandoned portals; 13 s for the whole file).

## T-R3. Spills that fail

A full disk emulated by the file size limit (`ulimit -f`, SIGXFSZ ignored: the store's
growth fails with EFBIG, through io_uring too); the session's other statements watched
after it.

- **Defect 3:** after one spill its store could not take, every later spill of the
  session failed: the results store's writer had failed and can only be rolled back
  (`Snapshot ... can't be updated: an update has failed`), and it was the session's for
  good. A SCROLL cursor's and a drained query's tables went the same way.
  **Fix:** a results store whose writer failed is retired (`Impl::retired`, by thread):
  what of it is alive keeps it, it is closed on its thread when nothing is, and the next
  spill gets a new store. The write error is in the user's terms: `could not write to the
  session's store "<path>"`, the store's error as DETAIL, a HINT naming the directory
  (--temp-dir, TMPDIR) and work_mem; its code the store error's (53100 for ENOSPC, 58030
  for EFBIG). Test `sql work_mem: T-R3, a spill on a full disk` (the limit set in the
  test's process).
- **Defect 4:** a cursor's query runs ahead of its FETCH (SS6c), and its error aborted the
  transaction at once: the statements after the DECLARE failed with 25P02 and no error
  had been seen, and a WITH HOLD cursor's COMMIT answered ROLLBACK, the block's writes
  lost without an error. Not only spills: `DECLARE c CURSOR FOR SELECT 1/(g-3) ...` did it.
  **Fix:** a producer's error aborts the transaction when it is given (`producer_next`:
  FETCH, `step()`); a COMMIT gives the error of a WITH HOLD cursor whose query failed
  (`hold_cursor_errors`), and rolls back. PostgreSQL's: the FETCH that reaches the error,
  or the COMMIT that runs the holdable cursor's query; a cursor not read to its error
  leaves the block to commit. pgdiff equal; test `SS6c T-R3: a cursor's error is given
  where PostgreSQL gives it`.
- Held:
  - a temporary table whose CREATE ... AS failed for room: the statement rolled back, the
    session's later temporary tables written and read (the session store's writer is the
    transaction's, rolled back at the statement's end);
  - a SCROLL cursor whose rows failed to be kept: its block aborted with the error at the
    FETCH, the next block's cursors and spills worked;
  - a spilled hash aggregate and sort after the failures.
- Cost: `producer_next` checks the error it gives: 2M rows stepped by msql (build/release)
  11,418.6-11,418.8 M instructions before, 11,418.4-11,418.5 M after.
- Left: the session store's own growth error (a temporary table's) is the store's raw
  message with its code, as the database's (X-R7).

## T-R4. Cursors and their producers

pgdiff `cursors_review.sql` (92 of 98 units equal), work_mem 64kB; msql and msqld.

- No defect found.
- Held:
  - three cursors read in turns (forward, SCROLL backward and absolute, a grouped one),
    CLOSE and a FETCH of the closed one;
  - a cursor's snapshot: the block's writes after its DECLARE not seen;
  - savepoints: a cursor declared after one gone at ROLLBACK TO, one declared before
    kept, its position kept;
  - pg_cursors before and after COMMIT, CLOSE ALL;
  - a WITH HOLD cursor over a temporary table read after DISCARD TEMP;
  - **DDL on an open cursor's relation** (DROP, TRUNCATE, ALTER, of a table committed
    before and of one made in the block, then a larger table made to reuse its blocks):
    the cursor's rows are right; the cursor is drained before the DDL runs (SS-L8), so
    no freed block is read;
  - **SCROLL and WITH HOLD cursors over 200,000 rows** (a third of them for the held
    one), 80 random FETCH ABSOLUTE, RELATIVE, BACKWARD, FIRST, LAST and MOVE, then 30
    after COMMIT: the transcript at 64kB (rows in the results store's tables) equals the
    one at 1GB;
  - **three portals of one session read in turns** over msqld (Execute with a row limit,
    Flush, 40 rounds, each switch draining the others: SS-L8), with spills: every row
    in order.
- Known differences, listed in the expected differences:
  - DDL on an open cursor's relation runs (PostgreSQL: 55006); it is safe here (above);
  - a cursor's query runs ahead of its FETCH by a batch and is drained before another
    statement (SS6c, SS-L8): `nextval` in a cursor read for 3 rows was called 256 times
    (PostgreSQL: 3). The design takes rows as having no side effects;
  - `is_scrollable` of a cursor without SCROLL over a plan PostgreSQL cannot scan backward.

## T-R5. The embedded entry points

The C API (SS6e: a database's calls on its home reactor), the Python package, `fork`.

- No defect found.
- Held:
  - **Three databases used by six application threads in turns** (60 calls each, chosen
    at random): a spilled query read 7,000 rows at a time by whichever thread came next,
    temporary tables made, grown and read with spills, spilled aggregates in blocks,
    DISCARD TEMP; every count right, no session file left after the closes. Test
    `capi: T-R5, spills and temporary tables from threads in turns`.
  - **A database closed under a statement read in part past work_mem** (and a temporary
    table): the statement reads its 40,000 rows on, and its finalize removes the
    session's files (the engine lives while its statements do). Test `capi: T-R5, a
    database closed under a spilled statement`.
  - **Python threads** on three connections: a cursor read in part, a second cursor's
    spilled aggregate between its fetches, temporary tables; every row, no file left.
  - **`os.fork()` with a session store open**, the child exiting normally (its atexit
    handlers run): the child is refused a database (MSQL_MISUSE's message) and exits 0;
    the parent's files stay and its session goes on.

## T-R6. The external algorithms on hostile data

50 queries against PostgreSQL at 64kB (equal keys, a key on most rows of both sides of a
join, NULL keys, values equal in different forms: 0 and -0, NaN, 1.0 and 1.00, char
padding; values longer than a spill's piece): all equal. The defects were in memory and
time: peak resident set measured per query (`RssAnon`, a file database of 1.8M rows of one
key) against an external sort of the same rows.

- **A hash join's inner side of one key** (W5). Its partitions cannot split one key; at
  the last level (depth 4) the partition was built in memory, all of its rows, after 4
  copies of them through the levels. A join of 3 rows against 1.8M rows of one key at 4MB:
  +282 MB, more than at 1GB.
  - Fix: at the last level a keyed join past work_mem goes to SS4d's block nested loop,
    which now compares the keys of each pair (NULL keys match nothing). A partition
    holding all the inner rows (the next bits would not split them either) goes to the
    last level at once.
  - Now +42 MB, 2.25 s (was 4.05 s).
  - Test `sql work_mem: T-R6, a hash join's inner side of one key`: every join kind,
    computed keys, NULL keys, at 64kB against 1GB. The memory is measured in a child
    process against a sort's; the old code fails it (+58 MB over the sort).
- **A DISTINCT aggregate's set of values** (listed as not bounded): `count(DISTINCT m)`
  of 1.8M values took 400 MB at any work_mem.
  - A sort of every value (PostgreSQL's way) cost 3.3 times the instructions of the set
    (15.0G against 50G on the probe below), so the fix is a hybrid.
  - An aggregate whose result does not depend on order (count, sum, avg, min, max, bool,
    var, stddev) keeps its (group, value) set up to its share of work_mem. Past it, the
    set is kept as it is, and a pair not in it goes to a spill, made distinct after the
    input by `run_distinct` (its partitions).
  - `array_agg`, `string_agg` and the json aggregates go through SS4f's sort, by group,
    keys and distinct values. A row equal to the one before is skipped; the seen set they
    also kept is gone.
  - Test `sql work_mem: T-R6, DISTINCT aggregates of many values`: 8 queries (groups,
    FILTER, ORDER BY, json, stddev, empty) at 64kB against 1GB, and the memory. The old
    code fails it (+80 MB).
- **An external sort's merge passes** (W3). Past 64 runs, the oldest 64 were merged into
  one run at the front, again and again, all in one growing file: writes grew as the
  square of the runs. 1.8M rows of three columns at 64kB (1,758 runs): 21 s and 400 MB,
  against 2.3 s for one column (879 runs). Windows without common keys (SS4g) inherited
  it.
  - Fix: a pass merges every run once, 64 at a time, into a new file, and the old file is
    freed.
  - Now 3.65 s and 209 MB.
  - Test `sql work_mem: T-R6, an external sort's merge passes`: an order with ties equal
    to the sort in memory (117 runs), and the memory of a three-column sort against a
    one-column one. The old code fails it (+83 MB, now +17).
- **A window's input of one PARTITION BY key** (SS4c): the same levels as the join's, each
  a copy of all rows; a file holding all the rows now goes to the last level (SS4g's
  chain) at once. `row_number() OVER (PARTITION BY k ORDER BY m)` at 4MB: 308 → 212 MB.
- **Costs** (build/release, msql, `perf stat -e instructions:u`).
  - Without spills (a GROUP BY of 2M rows, two DISTINCT aggregates of 1M, a hash join of
    300k, a sort of 300k): 14,427–14,461 M before, 13,618–13,836 M after.
  - DISTINCT aggregates of few values: `count(DISTINCT g % 1000)` over 1M, 1,321 M →
    1,240 M (the set as before; no RowSet per sorted aggregate).
  - Spilled, `count(DISTINCT md5)` of 300k at 4MB: the query's own work 1.94 G (the set
    in memory: about 1.3 G); the rest of the count is the reactor polling while the
    spill's I/O completes (counted on the same thread). 1M values: 1.23 s and 116 MB
    against 1.15 s and 210 MB at 1GB.
- Seen, not changed:
  - An external sort spilled costs about 3 times the instructions of the sort in memory
    (300k md5 strings: 6.6 G at 4MB against 2.1 G at 1GB), mostly the reactor polling
    while the spill's I/O completes.
  - The writer state of the session store grows with the bytes of a spill alive (SS6b's
    open item): the three-column sort's extra 17 MB.
  - Window functions needing a partition's later rows over one huge partition stay in
    memory (listed in sql-work-mem.md).

## T-R7. Spilled operators against those in memory, by generated queries

- No defect found.
- **V6's generator** (tests/sqldiff) with tables of 1,500–2,500 rows and FROMs of one or two
  tables, on msqld at 64kB against 1GB: seeds 1–40, 1,520 queries. 1,326 equal, 185 with
  the same error on both, 9 cancelled by the 20 s statement timeout on both, none
  different. About half the queries spilled (a sample of 40 under strace: 21 made the
  session's results store).
- **A generator of the spilling operators**, now `tests/sqldiff/spilldiff.py` and the ctest
  `spilldiff` (seeds 1–3; labels sqldiff, work-mem):
  - two tables of 4,000 rows: NULLs, one key on a fifth or a third of the rows, numerics
    equal in other scales;
  - aggregates with DISTINCT and ORDER BY;
  - windows with and without PARTITION BY;
  - joins of every kind on skewed keys;
  - set operations, DISTINCT ON, IN and EXISTS subqueries, sorts under LIMIT and OFFSET,
    recursive CTEs.

  msql runs them at 64kB and at 1GB. Seeds 1–60, 1,710 queries: all equal once the
  generator's own nondeterminism was removed:
  - window ORDER BYs made total;
  - unique ids in joins;
  - the representative of equal numerics.
- **The one difference left is not a defect.** It is which of equal numerics (1.0, 1.00)
  a group or a set keeps: the first in its input. Spilled, the rows of a group arrive in
  another order, so a GROUP BY d prints 1.0 where in memory it printed 1.00, and
  `avg(DISTINCT d)` has 16 digits instead of 20. PostgreSQL's pick depends on its plan
  the same way. The comparison takes such values as equal (sqldiff's `scale_free`, and
  quotients rounded to 12 digits).

## T-R8. Crashes and files

- **A crashed process's spills stayed while no process made a temporary relation**
  (defect). The directory was swept for dead processes' files only at a process's first
  session store, which is made by its first temporary relation. msql killed with -9
  during a sort left 234 MB in `msql-session-PID-0.results.mma`; the next process that
  only spilled did not remove it.
  - Fix: the sweep (once a process for a directory) runs at the first results store too.
  - Test `session store T-R8: a crashed process's files removed at a spill`; it fails
    without the fix.
- **The sweep trusted a file's pid alone** (defect). A file was removed when `kill(pid, 0)`
  found its pid dead in the sweeper's namespace, which goes wrong two ways:
  - A process of another pid namespace sharing the directory (a container with the
    host's TMPDIR) looks dead, and its live file was removed. Simulated by renaming a
    live session's file to a dead pid's name: a new session removed it. The live
    session went on, its descriptors open, but its space was no longer seen.
  - A dead process's pid, taken by another process, kept its files as long as that
    process lived.

  Fix: every store of a session flock()s its file while open (the SWMR file layer
  already did). A file is removed only when its lock can be taken, and either its pid
  is not alive or it is older than 10 s (the age covers a store between creating its
  file and locking it). Test: the SS-L1 test's sweep, a locked file under a dead pid
  kept, an unlocked one of a live pid older than 10 s removed.
- Held:
  - **msqld killed with -9 during a sort of 3M rows**, while a second msqld on the same
    `--temp-dir` held a temporary table and spilled. The killed one's files stayed until
    it was restarted. The restart removed them and none of the second's; the second's
    temporary table was intact. At the end no file was left.
  - **A second msqld started on the directory while the first held temporary tables and
    spilled**: the first's files kept, its temporary table and spills right.
  - **Eight msql processes started 0.3 s apart on one TMPDIR**, each a temporary table, a
    spill, pauses and writes: every result right, no file left.

## T-R9. msqld and the embedded engine under TSan

build/tsan (USE_TSAN), msqld, msql and the C API tests; `TSAN_OPTIONS=halt_on_error=0`.

- **A data race at the embedded engine's start** (defect).
  - `started()` (sql/embedded/embedded.cpp) read `Runtime::app` without its mutex, a
    plain pointer written under it. A thread could see it set and `pid` or `reactors`
    not yet written.
  - Consequences: `place()` divides by `reactors` (0), or a `pid` mismatch refuses the
    open as "forked" (MSQL_MISUSE). Both happen at the first `msql_open` on several
    threads at once.
  - Found by TSan in `capi: databases on eight threads compile at once`.
  - Fix: `app` is atomic, published (release) after `pid` and `reactors`, and read with
    acquire.
  - Mutation check: the old code gives 2 reports in 2 runs, the new none in 7.
- Clean, with no report:
  - tests/msqld/session_store_test.py (SS6, SS7 on `--threads 4`, the T-R2 part);
  - T-R2's scenarios: `--threads 4 --rebalance`, spills moved, cancel, terminate and
    timeouts mid-spill, suspended portals;
  - T-R4's three portals read in turns;
  - T-R8's two servers on one `--temp-dir` with kill -9 and restart;
  - the C API tests of SS6e and T-R5 (databases used by six threads in turns, with
    spills and temporary tables).

## T-R10. Resources over a long session and many sessions; the suite under ASan

msqld `--threads 4`, `--temp-dir` of its own. One session of 1200 statements, in turn:
temporary tables made from 3000 rows and dropped, spilled sorts, WITH HOLD SCROLL cursors
read after their commit, DISTINCT aggregates, errors, `DISCARD TEMP`. Then 300 sessions
one after another, each a temporary table and a spilled sort.

- **A commit of the database's OLTP store failed with CONFLICT** (defect).
  - `container {1|4b9352…}: changed by a function it called mid-operation`: the
    allocation map of the store. Seen in sessions' `CREATE TEMP TABLE … AS SELECT`, the
    commit of the statement's end (`Storage::end_statement`, the database's store, not
    the session's). Only under load (an ASan build or tests next to it): in 2 of about
    30 runs, 110 of the 300 sessions in one, 1 in the other; the same statement again
    passed. The store's state, shared by the sessions, made a run of them fail.
  - Cause: the allocation map's leaf walks (`touch_bits()`, `setup_bits()`) call their
    listener between two leaves, where the tree is whole and the walk finds its next
    leaf anew. The SWMR stores refill the allocation pool there
    (`ensure_leaf_update_budget()`, docs/allocation-pool.md), which changes the map. The
    guard against changes from within an operation (E-R12, 741961740) refused it; the
    commit failed when the pool ran short in the middle of a walk at a commit. The
    stack was taken by an `LD_PRELOAD` hook on `__cxa_throw` (gdb hid the timing: no
    failure in 20 runs under it).
  - Fix: `ctr_reentry_point(fn)` (bt_c_tools.hpp), a point of a mutation where the tree
    is whole and the operation holds nothing of it; `fn` may change the container. The
    walks call their listener through it.
  - Test: `the allocation map's leaf walks may change the map between leaves`
    (tests/unit/failed_mutation_test.cpp), a listener that sets other bits after the
    first leaf, for both walks. The old code fails it with the same CONFLICT. A store
    test was not found: runs of small commits and stores of every size did not bring
    the pool short in a walk.
  - After the fix, 10 runs under the same load: no failure, no exception thrown.
- Held:
  - **Descriptors and files**: 34 during the long session, 27 after it; 29 over the
    many sessions. Three session files during the long session, none after a session's
    end.
  - **Memory**: RSS 96 → 99 MB over the 1200 statements, 100–101 MB over the 300
    sessions (build/dev).
  - **ASan** (build/asan, LeakSanitizer on): the unit tests of the session store,
    work_mem, the producers and T-R1..T-R8; the C API tests; the long session and the
    300 sessions on the ASan msqld; tests/msqld/session_store_test.py (LeakSanitizer
    off: it does not run under the test's strace). No report.
  - The maxrss tests of T-R6 measure ASan's quarantine (freed memory kept, about
    256 MiB) under it: skipped under the sanitizers.
