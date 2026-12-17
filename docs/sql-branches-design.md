# Branches and history: SWMRStore as a database's store

Status: approved 2026-12-15 (the user chose section 8's recommendations: a point per
committed transaction; durable commits, retention 7 days; a branch is a database for
NOTIFY). Asked by the user on
2026-12-15: «Давай запилим теперь SWMRStore в msqld как отдельный тип хранилища с ветками
и историей (и соответствующими функциями). В качестве API можно взять Dolt. Или Neon, что
нам ближе. Мержа веток у нас пока что не будет, модель данных недостаточно проработана.»

## 1. What there is

**The store.** SWMRStore in COUNTERS mode (docs/store-spec.md) has what this needs:
- branches: `write(branch, fn)`, `write_branch_from(source branch | snapshot, new, fn)`,
  `remove_branch` (`main` cannot be removed, store-spec BR1), `branches()`, `branch_head(name)`;
- a history tree: every commit is a snapshot with a parent, a branch, a sequence number and
  a timestamp (`history_info()`); a snapshot is persistent or transient (HT6); a persistent
  one is readable by `open(id)` until removed (`remove_snapshot`, B13);
- copy-on-write sharing by block reference counters: a branch costs a superblock, a write
  copies only the blocks it changes.

It has no user metadata on a snapshot (the memory store has `set_snapshot_metadata`; SWMR's
history container keeps a timestamp, a TTL and flags). One writer at a time, store-wide.

**The SQL engine.** `Storage` runs on two stores: the memory store (an image written at
checkpoints) and OLTPStore (SWMR's code in QUEUE mode: one branch `main`, no counters, a
durable commit each, docs/oltp-store-design.md). msqld's `--store=oltp|memory`; `StoreKind`
has these two. A database's whole state is in its snapshot: the catalog, the containers,
sequences (docs/sql-engine-design.md; the rule of 2026-12-13: what is outside the snapshot
is a cache). So a snapshot of the store is a snapshot of the database, schema included.
`Storage`'s OLTP side is written against `IOLTPStore` (its reader hub, the threads' read
contexts of P3.1, the durable view).

## 2. The model: Neon's, with a Dolt-like SQL surface

**Dolt** versions tables like git: a working set, `dolt_commit()` making a commit with a
message, branches checked out per session (`dolt_checkout`, `USE db/branch`), `AS OF` on a
table reference, system tables (`dolt_log`, `dolt_branches`, `dolt_diff_<t>`), merge.
Its commits are explicit and are not SQL transactions.

**Neon** versions the storage: every committed transaction is a point of the history (an
LSN); a branch is a copy-on-write fork of the whole database at a point (a timestamp or an
LSN) of its parent; a branch is reached by a connection (its endpoint); the history is kept
for a retention window (point-in-time restore); time travel reads a past point by a branch
made there.

**Ours is Neon's**, because it is what the store is: a commit of a transaction is a
snapshot (Neon's LSN), a branch is `branch_from` a snapshot (copy-on-write of everything,
the catalog included), nothing is merged. Neon has no SQL surface (its API is HTTP), so the
names and shapes of the SQL functions and views follow Dolt's, prefixed `memoria_`, where
Dolt's notion exists here (branches, checkout, the log, the active branch); Dolt's working
set, explicit commits, staging, diff and merge are not taken.

## 3. Terms and laws

- A **database of kind swmr** is a file of a COUNTERS SWMRStore (`--store=swmr`,
  `StoreKind::swmr`, `CREATE DATABASE ... WITH STORE = swmr` as for oltp).
- A **branch** is a named line of snapshots; `main` always exists.
- A **point** is a persistent snapshot: its ID (text, the UUID), its sequence number, its
  commit time.
- A session has a **current branch** (`main` at the start, or the connection's, 4.1) or is
  **pinned** to a point (read-only, 4.3).

Laws (each with tests, as the engine's others):
- **BR-L1 commit is a point.** A committed transaction that wrote is exactly one new point
  on the session's branch, its parent the branch's head at the transaction's start; a
  read-only transaction and a ROLLBACK make none. (A transaction that only read does not
  move the head.)
- **BR-L2 isolation.** A branch's points see only their own branch's writes after the fork:
  writes on `b` are not visible on `main`, nor `main`'s after the fork on `b`. The catalog
  is part of it: DDL on a branch is the branch's.
- **BR-L3 immutability.** Reading a point gives the same rows every time, whatever was
  committed since on any branch (`memoria_snapshot()` read twice, same results).
- **BR-L4 fork.** `memoria_branch(new, at)` makes a branch whose head reads exactly as
  `at` (a branch's head, a point, a time: the last point committed at or before it on the
  current branch's ancestry).
- **BR-L5 retention.** A point younger than the retention, a branch's head, and a point a
  branch was made from while that branch exists are readable; an older point may be gone
  (`memoria_snapshot ... does not exist`, 2.2 in section 8: the policy).
- **BR-L6 protection.** `main` cannot be deleted; a branch a session has current or a
  transaction writes cannot be deleted (55006, object in use).
- **BR-L7 one writer.** Writing transactions on different branches serialize (the store's
  one writer): one waits for another as two on one branch do now (lock_timeout).
- **BR-L8 serial equivalence (P7's) per branch.** msqld's sessions on one branch keep the
  law of docs/msqld-parallelism-design.md; on different branches they are independent.

## 4. The SQL surface

### 4.1 Choosing a branch

- At the connection: the database name `app/feature` (Dolt's form; every PostgreSQL client
  passes it as `dbname`) opens database `app` on branch `feature` (3D000-like error if the
  branch does not exist: `branch "feature" of database "app" does not exist`).
- In a session: `SELECT memoria_checkout('feature')` (Dolt's `dolt_checkout`), refused in
  a transaction block (25001). The session goes on in the branch's database at its
  ReadyForQuery, its settings (SET's values, the search path) and prepared statements
  with it (G-R2: drivers prepare on their own); a statement is planned again on the
  branch at its next use, as after DDL (42P01 for a relation the branch has not, 0A000
  for a changed result). What else is of the branch's database does not move: a session
  with temporary relations, open cursors or LISTEN channels is refused (55000; DISCARD
  ALL first). In an extended protocol's implicit transaction a branch's operation and a
  checkout run until it writes (G-R1). A branch's deletion waits up to 5 s for sessions
  ending, as PostgreSQL's DROP DATABASE (G-R2). An
  embedded session's branch is its `Database`'s (`Database::branch(name)`): 0A000.
- `memoria_active_branch()` (Dolt's `active_branch()`).

### 4.2 Branches

- `memoria_branch(name text, at text DEFAULT NULL)`: a new branch at `at` — a branch's
  name (its head), a point's ID, or a timestamp (`'2026-12-15 10:00:00+00'`; points and
  times: BR3); NULL: the current branch's head. Refused in a transaction block (25001). Writes (it is a commit of the store: the new branch's first
  point). 42710 if the name is taken; 22023 for an `at` that names nothing.
- `memoria_branch_delete(name text)`: BR-L6.
- `memoria_branch_reset(name text, at text)`: the branch's head becomes `at` (Neon's
  "reset from parent" / restore): the branch is made again there; its later points go
  with the old branch (a removed branch's snapshots are transient). Refused for a branch
  in use (BR-L6) and for main (0A000: main is not removed).
- View `memoria_branches(name, head, head_sequence, head_time, made_from, made_at)`.

### 4.3 History and time travel

- A point's name is its snapshot's sequence number in the store (Neon's LSN: short, store
  wide, ordered; a snapshot's 256-bit ID does not fit a database name's 63 bytes).
- View `memoria_log(point bigint, parent bigint, branch, committed_at)`: the current branch's
  ancestry, newest first (Dolt's `dolt_log`); `memoria_points` all points of all branches.
- `memoria_snapshot()`: the point the current transaction reads, bigint (Dolt's `dolt_hashof`).
- A session pinned to a point: database name `app@<point or timestamp>` or
  `app/branch@<...>` (Dolt's revision databases, Neon's time travel by a connection),
  `memoria_checkout('[branch]@<point or timestamp>')`, `Database::at(at)` embedded. A point
  is a database of its own (its catalog the point's), read only (25006 for a write). BR3
  took this in place of `SET memoria.as_of`: a session's catalog is its database's, and a
  setting that changed it under the session's statements would need a second catalog in
  every session.
- Deferred (section 7): `AS OF` on a table reference (Dolt's `SELECT ... FROM t AS OF
  'main~3'`), so one query reads two points; diff functions.

### 4.4 Not taken

Merge, cherry-pick, rebase (the data model is not ready, the user, 2026-12-15); Dolt's
working set and staging; commit messages (section 8, question 1: they would be a
relation of the snapshot written by the transaction, not store metadata); tags (a branch
nobody writes is one; protected branches later).

## 5. The engine's changes

0. **The store: a SWMR store is an OLTP store with branches** (the user, 2026-12-15:
   «SWMRStore -- такой же, как и OLTPStore, только с ветками и счетчиками внутри.
   Транзакционная модель точно такая же»). Both are `FileSWMRStore<CowLite>`; what
   OLTPStore has, a COUNTERS store gets:
   - **read contexts** (P3.1 of docs/msqld-parallelism-design.md): sessions of other
     threads read the published heads through their thread's context. The hub publishes,
     at each consistency point, the head of every branch (all are durable then: the point
     wrote the cache's dirty blocks); a context opens a branch's head. A context's store
     is opened without the history container and the counters (as QUEUE's: the
     consistency point only) and follows the heads it opens.
   - **announcements are exact**: a context's slot holds the sequences of its snapshots in
     use and the head it is about to open, not their least (QUEUE's writer still takes
     the least). The COUNTERS writer evicts a snapshot (frees what only it reaches) only
     when no slot holds it and the published heads do not name it: a session reading an
     old branch does not stop the history's eviction elsewhere.
   - the cache bounds, device reads and resident bytes of OLTPStore's (C1-C4 of
     docs/msqld-cache-budget-design.md), and a copy (CREATE DATABASE ... TEMPLATE): the
     file at a consistency point, branches and history with it.
   Laws: **RC-L1** a block a context's announced snapshot reaches is not reused while it
   is announced; **RC-L2** a context reads only a published (durable) head; **RC-L3** the
   writer evicts every snapshot neither held, announced nor published (exactness); each
   with a test, the read contexts' tests of OLTP run on COUNTERS too.

1. **Storage over a COUNTERS store.** `Storage` gets a third store: an `ISWMRStore` in
   COUNTERS mode, behind what `Storage` already asks of OLTPStore (the writer, the head
   view, the threads' read contexts of P3.1, the durable view). The writer begins on the
   session's branch (`write(branch, ...)`), a read view opens the branch's head or a point
   (`open(branch)`, `open(id)`).
2. **Per-branch state outside the snapshot** is keyed by (database, branch): the catalog
   versions (P2), the plan and domain caches (P3.3), the sequences' caches, the read
   contexts' heads, NOTIFY's channels (a branch is a database for LISTEN: section 8,
   question 3). The rule of 2026-12-13 holds: all of it is a cache of a snapshot.
3. **msqld**: `--store=swmr`; the startup message `dbname` parsed as `db`, `db/branch`,
   `db@point`; `pg_stat_activity.datname` shows it as given; CREATE DATABASE ... STORE.
4. **Commit and durability**: a commit of a branch's transaction is the store's commit
   (a point). Durability (section 8, question 2).
5. **Retention**: at a commit, points older than the retention and not protected
   (BR-L5) are marked transient (`remove_snapshot`); the store evicts them.

## 6. Phases

| Phase | What | Tests |
|---|---|---|
| BR1 | 5.0's store (read contexts, exact announcements, cache bounds, copy); `StoreKind::swmr`, `--store=swmr`, `Storage` over a COUNTERS store on `main` only; the msqld and SQL suites run on it | the suites on swmr (as on oltp, P0.3); costs: a point query, an insert, a durable commit, against oltp |
| BR2 | branches: the session's branch, `db/branch`, `memoria_checkout`, `memoria_branch`, `_delete`, `memoria_branches`, per-branch caches | BR-L2, L4, L6, L7, L8 law suites; msqld sessions on two branches under TSan |
| BR3 | history: `memoria_log`, `memoria_points`, `memoria_snapshot`, pinned sessions (`db@point`, checkout to a point), retention; `memoria_branch` at a point or a time, `memoria_branch_reset` (both need points), `head_time` | BR-L1, L3, L5; a reopen keeps branches and points |
| BR4 | review rounds (adversarial), datascope over a swmr database's history | done 2026-12-16: series 12, docs/sql-branches-review.md (17 defects); datascope opens and checks a swmr database's file (G-R5) |

### BR1: as built (2026-12-15)

- The store (5.0): `ISWMRStore` has `reader_hub()`, `set_cache_bounds()`, `device_reads()`,
  `cache_resident_bytes()` (FileSWMRStore's; OLTPStoreImpl's unchanged); the hub keeps the
  branches' published heads and exact announcements (`OLTPReaderHub::announce`,
  `protected_sequences`); `HistoryTree::prepare_eviction(fn, keep)`; a context's store of a
  COUNTERS file opens at its point only and goes between the branches' heads
  (`HistoryTree::make_head`: one descriptor a snapshot). Tests:
  tests/unit/swmr_read_context_test.cpp (RC-L1 to RC-L3; RC-L1's fails when the keeping is
  taken out: a superblock read from a reused block), TSan clean.
- The engine: `StoreKind::swmr`, `Storage` over the SWMR family (`Shared::open_head`,
  `flush_store`, `begin_writer` on `branch`, `main` for now); savepoints are the undo log
  (F4), DDL after one is 0A000 as on OLTP; CREATE DATABASE ... TEMPLATE copies the file at
  a point (branches and history with it). msqld `--store swmr`: its sessions on any
  thread, as OLTP's. ctest: `swmr.sql` (the SQL suite, MEMORIA_SQL_STORE=swmr),
  `msqld.protocol_swmr` (the msqld suite on four threads, MSQLD_STORE=swmr); TSan msqld
  `--store swmr --threads 4`, 12 sessions with cancels: no report.
- Costs (build/release). Instructions (callgrind, sql_bench 20000, q_run): point 48715
  OLTP, 48351 SWMR; insert 233490305 OLTP, 232627230 SWMR. A durable commit (msqld, one
  connection, 1000 autocommit inserts, ext4 on the 970 Pro): 3.55 ms OLTP, 3.17 ms
  SWMR; with a database of 3M rows (285 MB): 5.40 ms, 5.01 ms.

### BR2: as built (2026-12-15)

- The engine: a store's shared state is `Storage::StoreHost` (the store, its one writer,
  the group commit and durability, the hub, the open branches); `Storage::Shared` is a
  branch's (its catalog's versions, its sessions, its durable view) over it. A point made
  by any branch's session sets every open branch's durable view (`Shared::set_durable`).
  `Storage::open_branch` (one `Shared` a branch: joined when open), `create_branch` (the
  store's writer, `write_branch_from` committed as a point), `delete_branch` (a commit of
  `main`'s writer; the branch's `Shared` marked removed, not reopened while deleting),
  `branches()`. `Database::branch(name)`: a database of the branch (its own `Core`: its
  sessions' registry, NOTIFY's, section 8 decision 3).
- A thread's read context is the store's; its heads are kept by branch (`ThreadReader`:
  BR2 found a thread's sessions of two branches sharing one head, one branch reading the
  other's rows).
- msqld: a branch's database is a `Hosted` of its own (`Hosted::branch`, `parent`; the
  store's `Hosted::branches`), opened at the first `db/branch` connection or checkout, on
  the store's home thread; its sessions count for the store's database (DROP DATABASE
  waits for them, 55006). A statement that names `memoria_` runs on the home thread (the
  store's calls). BR2 found the text test's case folding (`c | 0x20`) never matched `_`:
  letters only now. BR-L6 by the server's sessions of the branch (`ServerHooks::
  branch_in_use`); a deleted branch's database closed (`branch_deleted`).
- Tests: tests/unit/sql_branches_test.cpp (BR-L2, L4, L6, L7; reopen; errors),
  tests/msqld/branches_test.py, ctest `msqld.branches` (`db/branch`, checkout and its
  refusals, BR-L6, writers of two branches on four threads each commit read by a new
  session of its branch (BR-L7, L8), DROP DATABASE with a branch's session, restart).
  TSan: `msqld.branches`, the `[branches]` and `[read-context]` unit tests: no report.
- Costs (build/release, callgrind, sql_bench 20000, q_run; BR1's in brackets): point 48739
  OLTP (48715), 48383 SWMR (48351): the shared state's fields reached through the host;
  insert 232472179 OLTP (233490305), 231917989 SWMR (232627230). Not probed: a read on
  another thread than the home one finds its branch's head in the thread's map by name
  (one `std::map` lookup a statement).
- Open for BR4: in one full ctest (-j16) `msqld.protocol_swmr`'s review_q21 waited past
  the client's 20 s for an INSERT with lock_timeout 300 ms beside a COPY holding the
  writer; not again in 7 runs (alone and four at once).

### BR3: as built (2026-12-15)

- The store: a snapshot's metadata has its commit's time (`timestamp`, microseconds since
  1970; the field was there, never written) and its descriptor too;
  `ISWMRStore::expired_snapshots(before, max)` (persistent, not the root, not a head, not
  a branch's last commit, not a point a branch was made at: G-R4);
  `ISWMRStoreSnapshotBase::sequence_id()`.
- The engine: a writer of a store of branches commits a persistent snapshot (a point) when
  the retention is not 0, and removes, at most once a second, up to 256 points older than
  it (`Shared::keep_point`); `Storage::points`, `current_point`, `open_point` (a point's
  `Shared`, pinned: no durable view moves it, writes 25006, read on the home thread),
  `reset_branch`, `set_history_retention`; `at` is a branch's name, a point or a time
  (the newest point of the branch at or before it). A flush's consistency point is a
  system snapshot over the head: not a point, not a head (BR3 found it as an extra point
  and a head memoria_snapshot() did not read). A branch is made at a persistent point
  only and a removal makes the branch's points transient: `reset_branch` holds the point
  by a branch of the store's own (`\x01reset name`, no user's name) for its four commits;
  a reset a crash broke off is finished at the store's next open (G-R5).
- SQL: `memoria_snapshot()`, `memoria_branch_reset`, views `memoria_log`,
  `memoria_points`, `memoria_branches.head_time`; `Database::at`,
  `Database::set_history_retention`; msqld `db@at`, `db/branch@at`,
  `memoria_checkout('[branch]@at')`, `--history-retention SECONDS` (default 7 days).
- Tests: tests/unit/sql_branches_test.cpp (BR-L1 points of commits only; BR-L3 a point
  reads the same rows and catalog after commits and DDL, read only; a branch at a point
  and from a pinned session; at a time; reopen; reset; BR-L5 retention 1 s and 0),
  `msqld.branches` (`app@point`, `app@time`, checkout to a point and back, retention).
- Costs (build/release). Instructions (callgrind, sql_bench 20000, q_run): point 48786
  OLTP, 48424 SWMR; insert 233345984, 232920965 (one transaction: no change). A durable
  commit (msqld, 1000 autocommit inserts a run, 4 runs, ext4 on the 970 Pro): 4.8 to
  5.1 ms with the history (7 days), 2.8 to 2.9 ms with `--history-retention 0`; the file
  229 MB after 4400 commits against 8.1 MB: about 52 KB a kept commit (the blocks it
  changed, not reused while the point is kept).
- Open: the cost of a point a commit (above): its cause measured in G-R10
  (docs/sql-branches-review.md): ext4's journal commit at each fdatasync for the new
  blocks written into the file's grown, unwritten extents (933 jbd2 transactions for
  1100 commits against 1; on a raw partition 3.0 ms against 2.88 ms); to be cut by a raw partition, by the grown range made written
  without data writes (a decision), or section 8's 1(b) (explicit points); `expired_snapshots` walks the whole history (once a second) and
  the history tree holds a descriptor a point in memory: a week of a busy database's
  commits needs coarser points (older points thinned).

## 7. Deferred

`AS OF` per table reference (a query over two points: two views in one statement);
`memoria_diff(table, from, to)` (rows that differ between two points, by the key; it needs
the containers' walk side by side); tags and protected branches; merge (not before the
data model is).

## 8. Decisions (the user, 2026-12-15: the recommended ones)

1. **What a point is.** (a) Every committed transaction (Neon's; this draft); history grows
   with every commit, bounded by retention. (b) Only explicit commits
   (`memoria_commit('message')`, Dolt's), the transactions between them transient (cheaper
   history, a message per commit, a "working set" between commits). Recommended: (a), with
   (b)'s message as an option later.
2. **Retention and durability.** Retention: a time (`--history-retention`, default 7 days,
   Neon's default window is 1 day on free plans and up to 30) or a count. Durability: each
   commit durable (a consistency point per commit, as oltp's; measured cost) or at
   consistency points (SWMR's AUTO: a crash may lose the last commits, not corrupt).
   Recommended: durable per commit (msqld's promise now), retention by time, 7 days.
3. **LISTEN/NOTIFY and sequences across branches.** A branch is a database for NOTIFY
   (channels per branch) — recommended; sequences are in the snapshot, so a branch's
   nextval diverges from main's (as Neon's; Dolt's too).
