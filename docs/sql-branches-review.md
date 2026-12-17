# Series 12: adversarial review of branches and history

Status: done 2026-12-16, started 2026-12-15 (BR4 of docs/sql-branches-design.md; the user:
«Приступай к BR4»). Rounds G-R1 to G-R10 over BR1-BR3 (a SWMR database's store, its
branches, its history) and what they rest on. Each round tries to break what one part
promises, through its laws (BR-L1 to L8, RC-L1 to L3), its inputs, its failures and its
concurrency; it fixes what breaks, with a test, and logs what held.

## Plan

| round | focus |
|---|---|
| G-R1 | branches against transactions: DDL, sequences, FKs, savepoints, functions and procedures on a branch; a branch's functions inside them, beside a writer |
| G-R2 | msqld's sessions of branches on threads: checkout under load, a branch deleted while sessions connect, reads of two branches and of points; the review_q21 hang |
| G-R3 | a point's database: its catalog, temporary relations, cursors, prepared statements, a transaction's snapshot (BR-L3 inside one), reads off the home thread |
| G-R4 | retention against readers: points removed under pinned sessions, threads' heads, long transactions, a branch's made_at removed, a reopen past the retention |
| G-R5 | crashes: kill -9 during a branch's making, deletion, reset (its four commits), with writers; the store's check after |
| G-R6 | names: branch names and revisions (`/`, `@`, case, length, Unicode), database names with them, clients (psql, drivers) |
| G-R7 | branches and the server's databases: CREATE ... TEMPLATE, DROP, ALTER ... RENAME, pg_database, pg_stat_activity, the cache budget |
| G-R8 | NOTIFY, sequences, cancel and terminate across branches; a branch's function cancelled |
| G-R9 | the branch suites under TSan and ASan |
| G-R10 | costs: a kept commit's 2 ms and 52 KB (BR3's open item), the retention's walk |

## G-R1. Branches against transactions

Probed through msqld (`--store swmr --threads 4`) and the embedded engine: DDL,
sequences (they diverge: main and a branch each give 2 after the branch at 1), FKs and
savepoints on a branch, a branch's functions in SQL functions, procedures, DO, writing
statements, beside another session's writer.

- **Defect 1:** `SELECT mk('g')`, a SQL function whose body calls `memoria_branch`, from
  a session on another thread aborted the server (`fibers: primitive used from two
  schedulers`): msqld routes a statement that names `memoria_` to the database's thread
  by its text, and the function's call does not name it. Views had the same hole.
  **Fix:** `function_names_branches` (the body, and the functions it calls, name
  `memoria_`) makes the call a home statement (`calls_writing_function` at depth 0, by
  Query and by Execute; msqld's Execute did not ask it at all), views that name
  `memoria_` too; a branch's operation off its home thread fails 0A000 instead of
  touching the store. Tests: `msqld.branches` (`review_g_r1`: six sessions on the
  threads, by Query and by Parse/Bind/Execute).
- **Defect 2:** a branch's operation in a statement that writes (`INSERT ... SELECT
  memoria_branch(...)`, a procedure, DO) failed XX000 "A write transaction of this store
  is already running on this fiber". **Fix:** 25001 "a branch's operation cannot run in
  a statement that writes". Test `G-R1: a branch's functions in functions, procedures
  and writing statements`.
- **Defect 3:** a branch's operation waited for another session's writer forever: no
  `lock_timeout`, no `statement_timeout`. **Fix:** the write's timeouts (55P03). Test
  `review_g_r1`.
- **Defect 4:** by the extended protocol msqld runs a statement in an implicit
  transaction, and `memoria_branch` there failed 25001 "cannot run inside a transaction
  block", while the same text by Query ran. **Fix:** the storage knows a server's
  implicit transaction (`Database::set_implicit_transaction`); it is no block for a
  branch's operation or checkout until it writes; BEGIN in it makes it one.

Held: FK checks and savepoints on a branch; sequences per branch; checkout from a
function; `memoria_active_branch()` in a WHERE; a branch's operation in a batch after a
write (25001).

## G-R2. msqld's sessions of branches on threads

A load of 12 sessions (`--threads 4`, psycopg) checking out four branches at random,
updating, reading the head, connecting to `app@<newest point>` and `app/<branch>`,
beside a session making a branch, writing on it from a connection of it and deleting it,
20 s.

- **Defect 1:** `memoria_checkout` failed 55000 "the session has prepared statements"
  for 2690 of the sessions' checkouts: psycopg (as pgjdbc) prepares a statement on its
  own after five runs, so a checkout of a driver's session that ran anything five times
  was refused. **Fix:** the session's prepared statements (PREPARE's and Parse's) go
  with the checkout (`Database::adopt_prepared`, `Statement::move_to`): each is planned
  again in the branch's catalog at its next use, as after DDL (42P01 for a relation the
  branch has not, 0A000 for a changed result). Test `review_g_r2` (PREPARE and Parse,
  counts per branch, a main-only relation, back to main).
- **Defect 2:** `memoria_branch_delete` just after the branch's last client closed its
  connection failed 55006 (the server had not yet ended the session); 12 branches were
  left. **Fix:** as PostgreSQL's DROP DATABASE, sessions ending are waited for up to 5 s.
  Test `review_g_r2` (five branches deleted just after their session's Terminate).

Held: no server error and no lost update across the load; reads of points and branches
from other threads; the deletion of a branch with a session open is 55006 after the
wait. The BR2 open item (`msqld.protocol_swmr`'s review_q21 hang once): run repeatedly,
two at a time, below.
- review_q21: `msqld.protocol_swmr` run 6 times in a row beside another copy: all passed (114-121 s); the hang stays open, not reproduced.

## G-R3. A point's database

`app@<point>` and `memoria_checkout('@<point>')` sessions after commits, DDL and a new
relation on main; revisions malformed or out of range.

- **Defect 1:** `memoria_log` and `memoria_points` had the point as text: `ORDER BY
  point DESC` put 9 before 16. **Fix:** `point` and `parent` are bigint (the snapshot's
  sequence number), the redundant `sequence` column is gone, `memoria_snapshot()` is
  bigint. Test `Every committed transaction that wrote is a point (BR-L1)` (12 more
  commits, the newest point first, order by number).

Held: the point reads its rows and catalog (`later`, made after it, 42P01; pg_class and
information_schema of the point); writes, DDL, sequences 25006 (READ WRITE and
`default_transaction_read_only = off` do not lift it); temporary relations 25006 (as a
standby's: a point is read only, its session's catalog the point's); cursors (WITH HOLD
too), PREPARE, SERIALIZABLE; a branch made from a point session; prepared statements
carried to a point (a write 25006) and back; `app@`, `app@0`, `-1`, out of range, `1@2`,
a time before the first point, a name past 63 bytes: errors at the startup; a time in
the future reads the head.

## G-R4. Retention against readers

msqld with `--history-retention 1`: a session of a point with a cursor open, a
REPEATABLE READ transaction on main, a branch made at the point, while main's commits
age it out; a restart past the retention.

- **Defect 1:** a branch whose last commit was older than the retention disappeared from
  `memoria_branches` (and had no point): the commit is not the store's branch head when a
  flush's consistency point (a system snapshot) is over it, so the pruning took it.
  **Fix:** `expired_snapshots` keeps each branch's newest snapshot that is no system
  one. Test `msqld.branches` (`retention`: the branch listed, its last commit kept).
- **Defect 2:** a branch's `made_at` named the wrong point once the point it was made at
  was removed: the store puts a removed snapshot's children on its parent, and the walk
  found main's older point. **Fix:** as Neon keeps a parent's history at a child's
  branch point, a point a branch was made at is kept while the branch is. Test
  `retention` (`made_at` the point, its rows read past the retention).

Held: the point's session and its open cursor read on after the point was pruned (the
reader holds the snapshot); REPEATABLE READ too; a new session of a pruned point and a
branch made at it fail 22023; the branch made at the point reads and writes; after a
restart past the retention the branches, their rows and the kept points are there.

## G-R5. Crashes

msqld killed (SIGKILL) at a random moment (0.3 to 2 s) under three writers and a
session making, deleting and resetting branches at random; restarted; every listed
branch connected to, read, written and deleted; 45 rounds.

- **Defect 1:** a reset a crash broke off left its holding branch (`\x01reset name`)
  for ever: no user can name it, and its points stayed; a crash after its second commit
  left the branch deleted. **Fix:** `finish_resets` at the store's open: the branch made
  again at the held point when it is gone, the holding branch removed. Test `G-R5: a
  reset a crash broke off is finished at the open` (both cases; the reset's commits made
  by the store's API) and `[history]`'s reset (no holding branch's point after it).

Held: every restart came up, its branches read and written; the store's check
(datascope `check`, all snapshots) of an image taken at a kill finds nothing.
Open (G-R10): the start after a kill under load grew with the history, about 1 ms a
point (2459 points: 2.5 s; idle kill 0.6 s, a clean stop's start 0.33 s).

## G-R6. Names

Branch names of every kind made, connected to (`app/<name>`, psycopg and psql) and
checked out: case, spaces, `.` and `..`, quotes, backslashes, UTF-8, composed and
decomposed accents, `main `, `MAIN`, 63 and 64 bytes, empty, `/`, `@`, controls.

- **Defect 1:** a branch name of 63 bytes was made but could not be connected to: the
  startup cut `app/<name>` as a whole to 63 bytes (PostgreSQL's database name) and
  asked for a branch that is not there. **Fix:** the startup splits the name first, and
  cuts the database's and the branch's parts each to 63 bytes. Test `review_g_r6` (the
  branch and a point of it).
- **Defect 2:** DEL (0x7f) was taken in a name, the other control characters not.
  **Fix:** refused (22023). Test `review_g_r6`.

Held: names are bytes (`Feat` and `feat`, `é` composed and decomposed, `main ` are
distinct branches, as PostgreSQL's database names); `/` and `@` refused; quotes and
backslashes through SQL and the startup; psql's `-d app/Feat`, a connection string
`dbname=app@2`, `\dt` and `\l` on a branch.

## G-R7. Branches and the server's databases

`CREATE DATABASE ... TEMPLATE` of a database with branches, `ALTER DATABASE ... RENAME`
and `DROP DATABASE [WITH (FORCE)]` with sessions of its branches and points,
pg_stat_activity, pg_database, pg_database_size, msql_caches.

- **Defect 1:** `memoria_snapshot()` just after a branch's making (and after any flush
  over the head) named the flush's consistency point, a system snapshot: `app@<it>`
  failed "not kept". **Fix:** it names the point under it (the same rows). Test
  `review_g_r7`.
- **Defect 2:** the sessions of a branch's or a point's database were not in
  pg_stat_activity (not even their own): no pid to cancel or terminate them by from
  SQL. **Fix:** the server lists them, `datname` the session's database (`app/f`,
  `app@7`); pg_database, pg_database_size and pg_stat_database do not have them as
  databases (pg_stat_database counts their sessions with their database's). Test
  `review_g_r7` (the branch's session seen by another and by itself, terminated by its
  pid, no pg_database rows).

Held: a template's copy has the branches and their rows; RENAME and DROP wait for and
then refuse (55006) a database with a branch's session, take it once closed; DROP WITH
(FORCE) ends the branch's sessions (57P01); a database made again by the name has no
branches of the old; `pg_database_size('app/f')` 3D000 (a branch is no database).

## G-R8. NOTIFY, sequences, cancel and terminate across branches

No defect. Held: NOTIFY reaches the listeners of its branch's database only (a branch
is a database for NOTIFY, as decided); a sequence's values diverge per branch, setval
on a branch leaves main's; pg_cancel_backend stops a branch's pg_sleep, a PL/pgSQL
loop and a point's long scan in about the wait's 0.5 s (57014); pg_terminate_backend
ends a point's session (57P01); a branch's making waiting for another session's writer
is cancelled (57014), a deletion stops at statement_timeout, the branch kept.

## G-R9. Under TSan and ASan

`msqld.branches`, the unit tests `[branches],[read-context]` and the probes of G-R1 to
G-R8 (the G-R2 load 30 s, `--threads 4`) against build/tsan and build/asan msqld: no
report, no leak at a clean stop.

- **Defect 1 (found by the load):** after a branch's deletion, main's head was the
  deletion's commit, an empty transient snapshot: `memoria_log` listed it (a head is a
  point) and `memoria_snapshot()` named it, but `app@<it>` failed "not kept". **Fix:**
  the deletion's commit is kept as a point as every commit. Test `review_g_r7` (after a
  deletion the log's newest point is the session's and `app@` it connects).

## G-R10. Costs of the history

Release msqld, `--store swmr`.

- **A kept commit's 2 ms (BR3's open item), the cause measured.** 1100 autocommit
  inserts on ext4 on the 970 Pro: with history 4.98 ms a commit, 67.7 KB
  written a commit (`/proc/pid/io`), 933 jbd2 transactions; without (retention 0)
  2.82 ms, 38.6 KB, 1 jbd2 transaction. The file grows in 16 to 19 MB steps (not at
  each commit), so it is not the inode's size: a kept commit's blocks are new, written
  into the file's grown (unwritten) extents, and each fdatasync then commits ext4's
  journal to convert them. Without history a commit's blocks are the freed ones, already
  written. The growth itself does not block: 3 `posix_fallocate` calls of 26 to 53 us
  for 1100 commits, no hole punched (a temporary trace). On the raw partition
  (memoria-raw-2, `msqld --db <partition>`, which this round made possible: the store's
  file check asked a block device's file size) a kept commit is 3.0 ms against 2.88 ms
  without history: the history's own cost is the 0.1 ms of its writes. Not fixed here;
  options: a raw partition (no file system: docs/raw-device-design.md); the grown range
  made written without writing data
  (`FALLOC_FL_WRITE_ZEROES`, NVMe Write Zeroes: a question of the SSD rule against zero
  writes, the user's to decide); explicit points (design section 8, 1(b)). The extra
  29 KB a commit are the history's (its descriptor's entry, blocks not shared).
- **Decided (the user, 2026-12-16):** not fixed. The fast mode bypasses the file system
  (a raw partition); on ext4 the journal is the machine's setting (off or relaxed on the
  working SSD). A bigger growth step would not help: the grown range stays unwritten.
- **The file:** 44 KB a kept commit (50 000 commits from 8 clients on /dev/shm: 2.2 GB
  against 8 MB without history).
- **Memory:** a kept point costs about 1.2 KB outside the block cache (64 MiB
  `--cache-budget`: RSS 160 MB at 50 000 points, 218 MB at 100 000); without a budget
  the cache takes the history's new blocks (405 MB at 50 000).
- **The retention's walk:** `expired_snapshots` at 50 000 points: 0.4 % of the server's
  time under single-client commits (perf), linear in the points; a commit's latency at
  50 000 points on /dev/shm 0.53 ms.
- Open (design): a week's points of a busy database (10 commits a second: 6 M points,
  about 7 GB of memory, a walk of 6 M descriptors a second) need older points thinned or
  coarser (one a minute past an hour, say), and the walk an index by time.

## Summary

Status: done 2026-12-16. 17 defects fixed in G-R1 to G-R9 (G-R8 found none); G-R10
measured the history's costs and named their causes. Open: the ext4 journal cost of a
kept commit (a decision on the options above), points thinned past an age, the start
after a crash under load (G-R5, about 1 ms a point), `msqld.protocol_swmr`'s one hang
of BR2 (not reproduced in 12 runs).
