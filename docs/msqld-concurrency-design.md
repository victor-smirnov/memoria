# msqld: concurrent transactions as PostgreSQL's clients expect them

Status: draft 2026-12-17; CC1, CC2, CC4 (2026-12-20), CC7 and CC8 (2026-12-20) built, CC3 cancelled (the user, 2026-12-17:
the transaction model has no isolation levels; 2026-12-18: SQL tables get no row locks; 2026-12-20: a
locking SELECT is the transaction's first write); stages CC1–CC6 proposed (the user: «Потом вот:», the
concurrency group of the CRM compatibility report, about 90 of its tests).
Model kept: one writer per branch (docs/msqld-parallelism-design.md, Q2, P4). Readers read
the last durable snapshot and never wait.

## What the clients see today (measured 2026-12-17, msqld --data, durable)

1. **A COMMIT waits for another session's open write transaction.** This happens with no
   advisory lock and no load:
   - A: BEGIN; UPDATE (A holds the branch's writer);
   - B: UPDATE (B waits for the writer);
   - A: COMMIT. A's commit is made without a consistency point and waits for one (P4's
     group commit). The writer goes to B, whose store transaction is now open. A's
     consistency point needs the store's writer mutex, which B's open transaction holds.
   - A's COMMIT returns only when B's transaction ends. A client that commits B after A's
     COMMIT returns (the ordinary order) hangs forever. With an advisory lock of A that B
     waits for, nothing ends it (the report's offer-c5 and decline-reqinfo hangs).
2. **SELECT ... FOR UPDATE / NO KEY UPDATE / SHARE / KEY SHARE lock nothing.** A second
   session's FOR UPDATE of the same row returns at once, with the old value.
3. **The isolation level is a setting with no effect.** `transaction_isolation` is
   `serializable` by default (PostgreSQL's is `read committed`). Every level behaves alike:
   - a transaction's reads see its first statement's snapshot until it writes, and its
     writes go to the branch's head;
   - under READ COMMITTED a second SELECT does not see a commit made between the two;
   - under REPEATABLE READ and SERIALIZABLE, SELECT v, then UPDATE SET v = <computed>
     overwrites a commit made between them: a lost update, no 40001.
4. **A transaction that has not written gets 40001 for another session's DDL.** It gets
   it at its first write: "could not serialize access due to concurrent update". Under
   READ COMMITTED, PostgreSQL's next statement just sees the new catalog.
5. **The deadlock detector sees advisory locks only.** A wait for the branch's writer
   (and for the cluster's writer) is no edge, so a cycle through it hangs until
   lock_timeout or statement_timeout. With the defaults (0), that is forever.

PostgreSQL's clients (Prisma's P2034 is 40001) retry 40001 and 40P01. They do not expect
either where PostgreSQL waits, and never expect a hang.

## Decisions

### CC1. A consistency point of the head while a writer is open (the store)

The fix of (1) belongs to the store. Every other fix leaves a COMMIT waiting for someone
else's transaction:
- making the next writer wait until the earlier commits are durable puts one flush between
  any two write transactions, and group commit is gone (P4 measured 3184 commits/s at 32
  clients, 217 without grouping);
- a detector edge turns the hang into a 40P01 after deadlock_timeout, and the wait stays.

So the store gets `flush_head()` (QUEUE and COUNTERS): the last commit made durable
without the writer's lock. It writes what a consistency point at that commit would have
written:
- the head's superblock with the next consistency-point sequence, and its slot;
- QUEUE: the eviction queue's committed entries. An open writer's frees are its own until
  its commit, and its own entries are not the store's yet (`do_commit`);
- COUNTERS: the store's counters are the committed ones (`do_commit` applies a writer's).

It writes the dirty blocks and the barrier first, as `do_prepare`. An open writer's dirty
blocks may go too. No durable header reaches them, and the cache redirties a block
changed while its write is in flight (block_cache.hpp, C3). After the barrier and the
header write:
- the history marks the head as consistency point 1 (the old one becomes 2);
- the read contexts get the head (`reader_hub_`);
- QUEUE's young set is cleared: the blocks born up to the head are durable now. The open
  writer's born blocks are in its own list until its commit.

What an open writer decided before such a point, and must decide again at its prepare:

- **Its superblock's consistency-point sequence.** It was copied from the head at begin.
  A point at the head took the next slot, so the writer's next point takes the one after:
  prepare starts from the store's last sequence, not the copy. Two points in one slot
  would leave a crash with an older point whose blocks may be reused.
- **The last consistency point it compares with.** At prepare it is the store's current
  one (`consistency_point_snapshot_descriptor_`, its allocation map):
  - COUNTERS: a block the writer freed as "allocated in the head, free in the last
    consistency point" (postponed to its commit) may be allocated in the new point. It
    moves to the head's list deferred to the next point (`add_cp_postponed_deallocation`).
  - The same check applies to the evicted snapshots' blocks of its prepare.
- **QUEUE's young entries.** A block the writer queued as young (born after the old
  point, so no durable header reached it) is reached by the new point. At prepare it
  moves to the ordinary queue, so the law of O7 holds: a young entry is no block a
  durable header reaches. The model found this as built first. Young release counted
  readers only, and the store's `check()` saw "reached by the last consistency point
  and is a young entry".

Laws (store tests, both modes, file and raw device):
- **CC1-L1.** After `flush_head()` with a writer open, a crash image opens at the head,
  its contents equal to the head's. A writer committed after it, without a point, is not
  in the image.
- **CC1-L2.** A writer open across a `flush_head()` commits with a point, or without one
  and a later `flush_head()`. Either image opens at its commit, and `check()` is clean.
- **CC1-L3.** A writer open across a `flush_head()` rolls back. The image opens at the
  head, and the writer's blocks are free.
- **CC1-L4.** Many `flush_head()` calls during one writer's life use alternate slots. A
  crash between any two writes opens at one of the last two points.
- **CC1-L5.** No block a durable header reaches is reused before a later point leaves it
  out. The checker covers every allocation in a randomized run with crashes at every
  write.

Msqld: P4's group commit calls `flush_head()`, so a COMMIT waits for its point's I/O
only. CHECKPOINT on the OLTP store calls it as well.

COUNTERS (msqld --store swmr): `flush_head()` is refused. A block freed under the last
point is deferred to the next commit that makes one, so points made outside commits would
defer them forever. Msqld's SWMR store keeps `flush()` instead. A writer takes the branch
only when every commit is durable: it waits for the group's point before it begins, and
checks again once the branch is its own. A commit made while it waited makes it let go
and wait again. Commits group only while no writer is open. The cost is the SWMR store's
grouping, not a hang.

### CC1 as built (2026-12-17)

- `IOLTPStore::flush_head()` (`SWMRStoreBase::flush_head`, QUEUE only):
  - `writer_preparing_` and `head_flushing_` (a fiber mutex and condition) keep a
    writer's prepare and a head's point apart;
  - a writer's prepare follows a point made since its begin (`follow_consistency_point`):
    the last point's descriptor, its superblock's sequence, its young entries moved.
- tests/model/oltp_store_model_test.cpp:
  - `flush_head()` with no writer open;
  - `flush_head()` between the operations of an open writer, a crash copy taken under
    it.
  Runs of 8 seeds, and of 4 seeds at scale 4 with a 1 MiB cache, are clean.
- **Found on the way:** a `copy_to()` copy's two header slots name the same snapshot
  (the other slot is a stand-in). Opened, it made two descriptors of one snapshot, and
  one leaked at close ("Zero refcounter for attached snapshot descriptor!"). The open
  now makes no second consistency point of the same snapshot.
- tests/msqld/concurrency_test.py (msqld.concurrency), on the OLTP, SWMR and memory
  stores:
  - A's COMMIT while B waits for the writer, then holds it (it hung before);
  - the report's advisory cycle (durable stores);
  - eight clients' explicit transactions at once.
- The memory store's msqld runs one transaction at a time (its `owner_`): A's statements
  wait for B's open transaction. The advisory cycle through it is CC2's.

### CC2. The waits-for graph has every wait

One graph per database (the session registry), and the cluster's for its writer:
- an advisory wait, as now;
- **a wait for the branch's writer**: an edge to the session holding it. The writer
  records its holder's session, not only its storage;
- **a wait for the cluster's writer**: an edge to its holder;
- after CC1, a COMMIT's wait for durability depends on no session and is no edge.

Every wait looks for a cycle once, after `deadlock_timeout`, as the advisory wait does
now. A cycle is 40P01 with PostgreSQL's DETAIL, one line per edge, for example:
"Process 12 waits for ExclusiveLock on the writer of database 5; blocked by process 34."
The session that found it fails, as in PostgreSQL (DeadLockCheck in the waiting
backend). `pg_locks` shows the writer and the waits for it (locktype `transactionid`,
one row per session in a transaction that holds or waits for the writer).

### CC2 as built (2026-12-17)

- `Storage::WaitHooks` (engine.hpp) replaces the wait hook: `waiting(on, holder)` (the
  pg_stat_activity entry and the edge), `deadlock()` (the cycle's DETAIL), `deadlock_after()`
  (the session's `deadlock_timeout`), `tag()` (the session's registry entry). The branch's
  writer records its holder's tag (`BranchWriter::tag`, and an atomic `writer_tag` that
  `pg_locks` reads from any thread). Both wait loops (a thread's, a fiber's) refresh the
  edge when the holder changes and look for the cycle once per holder after
  `deadlock_timeout`; the hooks run with the writer's lock released.
- `SessionEntry::waits_for` / `waits_since` (under the registry's mutex) is the edge;
  `adv::deadlock` follows it besides the advisory edges, only to a live entry, and names it
  "Process A waits for ExclusiveLock on the writer of database D; blocked by process B."
  The message, DETAIL and HINT are PostgreSQL's.
- The cluster's writer: its holders are sessions of other databases (other registries), so
  a wait for it is shown (wait_event Lock) and makes no edge here; a cycle through it ends
  by `lock_timeout`, as before.
- The memory store's msqld (`Server::acquire`, its `owner_`): the same edge to the owner's
  session (`Settings::set_waiting(on, acquired, holder)`), the cycle looked for after
  `deadlock_timeout` (`Settings::deadlock_cycle()`).
- **A failed transaction lets go at its error** (PostgreSQL's AbortTransaction releases the
  locks then, not at ROLLBACK): `Storage::abort()` with the writer held and no savepoint
  (nor a two-phase prepare) rolls the store's transaction back at once and leaves the block
  open, aborted (only its end runs). With a savepoint the writer stays until ROLLBACK TO
  or the end (PostgreSQL keeps the locks taken before the savepoint too). The memory
  store's msqld lets go of `owner_` then (`Database::transaction_released()`,
  `Server::release_owner`), the session still in its block. Without this the deadlock's
  victim held the writer its other side waited for until the client's ROLLBACK.
- `pg_locks`: rows of locktype `transactionid` while the writer is held: the holder's
  `ExclusiveLock` granted, each waiter's `ShareLock` not granted with its `waitstart`;
  `transactionid` is the holder's pid (no transaction IDs here), so the usual query joining
  waiters to holders by `transactionid` finds them.
- Tests (tests/msqld/concurrency_test.py): `writer_deadlock` (the cycle writer + advisory
  lock on the three stores: one side's 40P01 with the cycle's DETAIL after
  `deadlock_timeout`, the other's statement at once, the survivors' writes), and
  `writer_wait_shown` (pg_locks, pg_stat_activity, the join to the holder; OLTP and SWMR:
  on the memory store a third session's query waits for the database too). A watchdog
  dumps the server's threads once a statement has run for 10 s (a hang of two clients in
  `many_clients` on the SWMR store seen once under ctest, not reproduced in about 60 runs
  since).

### CC3. Isolation levels as PostgreSQL's — CANCELLED (the user, 2026-12-17)

Not built: READ COMMITTED and REPEATABLE READ as PostgreSQL's do not fit the transaction
model (one writer per branch; a transaction that writes reads the branch's head, not its
snapshot). A prototype (statement snapshots for READ COMMITTED, 40001 by containers changed
since the snapshot for REPEATABLE READ and SERIALIZABLE) worked, but it was coarser than
PostgreSQL's (a read of a table changed since the snapshot after the first write was 40001)
and changed the semantics every embedded user and test relies on. The isolation level stays
a setting shown as asked; the work is that the locks clients rely on do not break (CC2; row locks: none, CC4).
The text below is the design as it was proposed.


`default_transaction_isolation` is `read committed`, as PostgreSQL's.

- **READ COMMITTED.**
  - A statement of a transaction that does not hold the writer reads a fresh snapshot,
    the last durable one, taken at the statement's start.
  - A statement that writes, or locks rows (CC4), takes the writer before it reads
    anything, and reads the head (the transaction's own writes over the last commit). No
    concurrent writer exists then, so PostgreSQL's EvalPlanQual has nothing to do: the
    rows it would re-read are the rows it reads.
  - A statement that meets a catalog changed by another session's commit (DDL), when
    its transaction has not written, is bound again and runs again: no 40001. A
    transaction that has written already keeps 40001. Its own catalog may be stale, and
    PostgreSQL would have waited for the DDL's lock.
- **REPEATABLE READ.** The transaction's snapshot is taken at its first statement, as
  now. When it first takes the writer and commits were made since its snapshot:
  - every row it then updates, deletes or locks is looked up in its snapshot;
  - a row that is missing there or differs is 40001, "could not serialize access due to
    concurrent update" (PostgreSQL's ExecUpdate / heap_lock_tuple under IsolationUsesXactSnapshot);
  - an INSERT that hits a key inserted since is 23505, as PostgreSQL's.
  - The check costs nothing while the snapshot is the head: one comparison of commit
    counters per statement.
- **SERIALIZABLE.** As REPEATABLE READ, plus the tables the transaction read before
  taking the writer:
  - if a commit since its snapshot changed one of them, taking the writer is 40001 ("could
    not serialize access due to read/write dependencies among transactions");
  - writers then run one at a time on the head, so the order of their writer
    acquisitions is a serial order;
  - read-only transactions read one snapshot and never fail.
  The granularity is the table, coarser than PostgreSQL's SSI (predicate locks): more
  40001s, never an anomaly.
- The store records, per commit, the tables it changed: a map from a table's OID to the
  commit sequence that last changed it, in the store's shared state, empty at open.

### CC4. Locking SELECTs: the transaction's first write (the user, 2026-12-18)

SQL tables have no row locks, and will not have them: the data path has no locks. A
transaction that writes holds the branch's writer to its end and reads the head; no other
session changes a row meanwhile, so every row it reads is protected already.

PostgreSQL's clients protect a read-then-write with a locking SELECT inside a plain BEGIN
(Prisma's interactive transactions can not say BEGIN READ WRITE). Such a SELECT (FOR
UPDATE, FOR NO KEY UPDATE, FOR SHARE, FOR KEY SHARE, NOWAIT and SKIP LOCKED parsed and
ignored) is the transaction's first write, as an INSERT would be (CC7):
- The branch's writer is taken before the statement reads (waited for as a write's:
  `lock_timeout`, `statement_timeout`, the waits-for graph of CC2). Nothing is locked; the
  writer is taken one statement earlier than the transaction's first DML would take it.
- The statement and the rest of the transaction read the head: another session's commit
  since the transaction's snapshot is seen, and no other commit comes until its end. Two
  transactions that read a row FOR UPDATE and then change it run one after the other, as
  under PostgreSQL's row lock.
- It is a write only for a table of the database (`Binder::locks_rows`): a temporary
  table's locking SELECT is a read, as is one outside a transaction block (its statement
  is its transaction) and one in a READ ONLY transaction.
- A function's locking SELECT (PL/pgSQL's SELECT ... INTO ... FOR UPDATE) takes it too.

Divergences from PostgreSQL, stated:
- FOR SHARE and FOR KEY SHARE take the writer as well, so two sessions' shared locking
  reads wait for each other where PostgreSQL lets both in.
- NOWAIT waits like a plain locking read; SKIP LOCKED skips nothing (no row is ever locked
  by another session once the writer is held).
- A transaction whose locking SELECT only read holds the others' writes back to its end.
- In a READ ONLY transaction a locking SELECT reads (PostgreSQL's 25006 is not given).

LOCK [TABLE] is parsed and checked as PostgreSQL's (a transaction block at the top level,
the relations tables or views, PostgreSQL 17's privileges of the mode) and locks nothing
(tests/pgdiff/inputs/lock_table.sql).

A transaction's advisory lock (`pg_advisory_xact_lock`, `pg_try_advisory_xact_lock`, their
`_shared` forms) takes the branch's writer and nothing else (the user, 2026-12-20: no SQL
locks inside a transaction; the functions stay for the clients' sake and go later): no
advisory lock is held, a READ ONLY transaction's takes nothing, `pg_locks` shows the
writer, not an advisory row (tests/pgdiff: advisory_lock, arrays_advisory_hostile). A try
upgrades the transaction to the writer as the waiting form does: it waits for the writer
as a write (`lock_timeout`) and is true. The clients' use is a read-then-write under a key
(the CRM's lockDealAutomation), and the writer protects more than the key would. The
session's locks (`pg_advisory_lock`, `pg_try_advisory_lock` and their forms) stay advisory
locks: their holder (a job's singleton, held for minutes on its own connection) would hold
the writer, the job's own writes on other connections waiting for it (seen 2026-12-18
against the CRM's tests, when every form took the writer).

The writer is meant to be short. A client's long transaction (the CRM's singleton) is
split into short ones that synchronize by other means (a lease row, a version column
checked by the write: optimistic concurrency), not kept open under a lock (the user,
2026-12-20).

Locks may come later, not for SQL tables, as a separate service (the user, 2026-12-18).

### CC7. A transaction's kind: READ WRITE, READ ONLY, a plain BEGIN (the user, 2026-12-17)

Memoria's transactions are of a kind from their start: a reader reads a snapshot, a writer
writes the branch's head and reads what it writes. A plain BEGIN does not say which, and a
reader's snapshot can not become a writer (a writer begins on the head). PostgreSQL's
behaviour is not emulated (no waits of DDL for readers, no row locks); the divergences are
stated instead. The kind is said with PostgreSQL's own modes:

- **`BEGIN READ WRITE`** (`START TRANSACTION READ WRITE`): the branch's writer taken at the
  BEGIN, waited for as a write's (`lock_timeout`, `statement_timeout`, the waits-for graph
  of CC2). Every statement reads and writes the head through it: one snapshot, its own
  writes, no 40001 (no other writer exists until its end). The correct way to write a
  transaction that reads first. The writer is held to the end, so such transactions run
  one after another: a READ WRITE that only reads holds the others' writes back.
- **`BEGIN READ ONLY`**: a reader for the whole transaction, its first statement's snapshot
  (as before); a write 25006 but the session's temporary tables'.
- **A plain `BEGIN`** (dynamic; also `SET SESSION CHARACTERISTICS ... READ WRITE`'s default,
  and `SET TRANSACTION READ WRITE` inside): a reader until the first write (a locking
  SELECT is one, CC4); then the
  writer, begun on the head, and from then on every statement reads and writes through it.
  Two reads, one before and one after the first write, may differ (the others' commits
  between them): READ COMMITTED's anomaly, a known divergence. Another session's DDL
  committed meanwhile is taken with it: the head's catalog, the statement bound again, no
  40001 (it was: "could not serialize access due to concurrent update"). A writer taken
  inside a running statement (a function's write under a SELECT, nextval) or after the
  transaction changed its temporary relations still meets the old catalog with 40001: the
  running plan, the uncommitted temporary catalog can not be bound again.

### CC8. The memory store's readers do not wait (the user, 2026-12-20)

msqld on the memory store kept P4's `owner_` (`Server::acquire`): a transaction, a reading
one too, held the database from its first statement to its end, and every other session's
statement waited for it (BEGIN and SELECT too; 55P03 at `lock_timeout`). Seen in series 14
(N-R10, docs/extensions-partitions-review.md). The memory store goes the OLTP store's way
(P4): no database lock. The engine has had what it needs since P0.1 and P0.1b: a statement
that reads runs on the committed snapshot (`master()`), a transaction takes its branch's
writer at its first write (or at BEGIN READ WRITE, CC7) and waits for it in `Storage`.

- **Waits as fibers.** A server's sessions of a memory store are fibers of its home thread
  (A-R2: its database is that thread's alone). A writer waited for as a thread blocked the
  thread, and one held by a session of the same thread was 40P01 at once.
  `Database::set_fiber_sessions()` makes the store's waits the OLTP store's: the writer, a
  timeout (55P03), a cancel (57014) and the waits-for graph (CC2) as there. A program
  that runs a memory store's sessions on threads keeps the threads' waits.
- **No `owner_`.** `Server::acquire` marks the session's transaction (`held`) and takes
  nothing, for every store; `release_owner` goes.
- **Checkpoints.** The memory store's image (`store()`) is refused while a snapshot is
  active, a writer's branch. It is written when no session holds or waits for a writer
  (`Database::writing()`): at a transaction's end, as before between two transactions,
  and by the timer. A reader's open transaction does not hold it back. Under writers
  that never stop the timer finds no gap; the image waits for one (P4's OLTP store has no
  image to write). A CHECKPOINT statement waits, as a fiber, for the writers' end,
  bounded as a writer's wait (55P03 at `lock_timeout`, 57014 at a cancel).
- **Unchanged.** The memory store's sessions stay on the home thread (`runs_here`); a
  writer begins on the head, so what a plain BEGIN read before its first write may differ
  from what it reads after (CC7's divergence, now on the memory store too).
- **Tests.** msqld.concurrency's memory-store cases expect the OLTP store's results; a
  reader's open REPEATABLE READ transaction while another session inserts, creates a
  table and commits (the reader sees its snapshot, the writer does not wait); a checkpoint
  while a reader is open (written) and while a writer is open (written after it ends);
  CHECKPOINT beside a writer (it waits; 55P03 at `lock_timeout`).

Built (2026-12-20): `Database::set_fiber_sessions()` and `Database::writing()`; msqld's
`owner_`, `release_owner` and the lock's wakes gone, `acquire` the same for every store;
`Storage::save` of a memory store waits for the writers. msqld.concurrency runs every case
on the memory store too (the advisory cycle, pg_locks' rows of a wait, the transaction
kinds, `readers_do_not_wait`); the psql demo shows a read beside a writer and a write that
waits. Costs: no statement's path gains work (a server's statement takes no lock now; a
writer is waited for as a fiber, one fiber mutex a transaction's first write, as on the
OLTP store).

### CC9. A transaction's end sees what its writer saw (2026-12-20)

Found by the CRM's fcs-jobs-races: A commits a row while B waits for the writer; B then
meets 23505 on the key and rolls back; B's next read, outside a transaction, does not find
A's row. A commit of rows on the OLTP store lets the writer go before its group's flush
(P4), and B's writer began on that head; a read opens the published head, the durable
one, which did not have A's commit yet. PostgreSQL's waiter goes on only after the commit
it waited for is visible to all.

A transaction that ends without a commit (a ROLLBACK, an error's end, an autocommit
statement's failure) now waits, as a commit of rows does, until the commits its writer
began on are published (`Impl::writer_seen`, `see_durable` at `end_statement`); a commit
waits for its own, later, sequence already. The writer still begins on the head at once
(the group commit keeps grouping); SWMR's writer begins on a durable head (CC1), the
memory store has no unpublished head. Reproduced on a real disk (48 of 48 rounds missed
the row), and in /dev/shm with the ROLLBACK and the read sent at once after the error:
msqld.concurrency's `unique_winner_seen` (40 rounds on each store; it fails without the
wait). Costs: a load and a branch at a statement's end; not measured by a probe.

### CC5. Sequences

`nextval` takes the writer now, so a transaction that only called nextval blocks every
writer until its end. PostgreSQL's nextval never waits for a transaction. CC5 is decided
after CC1–CC4 are measured against the report's tests. It is not part of this plan's
first build.

### CC6. Tests and costs

- tests/msqld/concurrency_test.py (msqld.concurrency):
  - the report's cycles: COMMIT then a waiting writer; an advisory lock of the committer
    that the next writer waits for;
  - FOR UPDATE order and values;
  - NOWAIT;
  - READ COMMITTED's fresh snapshots and DDL;
  - REPEATABLE READ's and SERIALIZABLE's 40001s;
  - deadlocks through the writer, answered by 40P01 within deadlock_timeout plus a margin.
  All of it under durable and memory stores.
- tests/pgdiff: isolation-level inputs that run sequentially (one session's view of its
  own levels) where PostgreSQL agrees.
- Costs: P4's table again (release msqld, 970 Pro, 1/8/32 clients). Point queries'
  instructions (sql_bench q_run) before and after CC3's per-statement snapshot.

## Stages

1. CC1 store `flush_head()` and its laws; P4 uses it; the hang scenario as a msqld test.
2. CC2 graph with writer edges (built, see CC2 as built).
3. CC3 isolation levels: cancelled (see CC3).
4. CC4 locking SELECTs: built (2026-12-18), the transaction's first write; no row locks.
5. CC7 the transaction's kind: BEGIN READ WRITE takes the writer; a plain BEGIN follows the head's catalog at its first write.
6. CC8 the memory store's msqld without a database lock (the readers do not wait).
7. CC9 a transaction ended without its commit waits for what its writer saw to be published.
8. CC6 tests and costs throughout; then an adversarial round over the whole.
