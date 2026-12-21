# msqld on many cores: workers, a writer, a balancer

Status: draft, 2026-12-12. Decided by the user (2026-12-11): an explicit balancer of sessions
onto worker threads; long statements yield cooperatively; the writer on a dedicated worker,
reached through a queue; admission control; NOTIFY, pg_stat_activity, cancel and the cache work
across workers. Decided by the user (2026-12-12): msqld moves from the memory store to
SWMRStore / OLTPStore (section P0), no savepoints there for now (since 2026-12-15 they are an undo log, docs/sql-functions-design.md F4); the block cache is one per
NUMA node, branch blocks replicated across nodes, tasks bound to nodes dynamically (P3, Q1).
Proposed here, not yet decided: everything marked
**(proposed)**.

## Why

msqld is for OLTP: point queries, IO-bound, many more sessions than cores and than IO
channels (disks times each disk's internal parallelism). A thread per session with the kernel
scheduling them would do, but Memoria's runtime has a thread per dedicated core and concurrency
by fibers (docs/fibers-design.md, docs/reactor-queues.md): massive concurrency hides IO
latency, and the application, not the kernel, decides what runs where. So the server needs an
explicit balancer that puts sessions on workers by their load.

Today msqld is one reactor thread: every session is a fiber of it, all of them share one
`sql::Database` (one `Engine`), a session's state is swapped in around each of its statements
(`Session::with_settings`), and one transaction at a time holds the database (docs/msql-design.md,
M3). Q-R27 showed how fragile the swap is (one session's SET LOCAL ended in another's
settings).

## Ground rules

- **Fibers do not move between threads** (docs/fibers-design.md). What moves is a fiber's
  *task*: stopped at a stop point, prepared, handed to another worker, started there on that
  worker's fiber and stack. Thread-local and stack-bound state (`StackAnchor`, `tls_session`,
  `extra_float_digits`' thread value, the interrupt) is set up again at the start of each run
  on the new worker; nothing of it is carried across.
- **A statement runs on one worker** from its start to its end. Hand-over points are between
  statements (a session idle, or between a transaction's statements, below).
- **Messages between workers** are the reactor's: the SPSC matrix (`run_at`, `run_at_v`,
  `run_at_async`), objects owned by a CPU as `CpuOwnedPtr` (docs/memory-design.md). No locks on
  the hot paths (the concurrency model of the stores).

## P0. The store: SWMRStore / OLTPStore (decided 2026-12-12)

msqld's database lives today in a memory store saved whole to its file at checkpoints
(`Storage::save`, Q-R39). It moves to SWMRStore, in OLTPStore's QUEUE mode for durable
commits (docs/swmr-aio-design.md, docs/oltp-store-design.md). Consequences:

- **Durability per commit**, no whole-file save; the checkpoint and the `.tmp.<pid>` files of
  Q-R39 go away for the server. **(proposed)** The embedded `sql::Database` keeps the memory
  store as an option (tests, in-memory databases); the server's default is OLTPStore.
- **Snapshots.** A reader opens a committed read-only snapshot (`open()`), the role
  `IMemoryStore::master()` plays now. The writer's transaction is one writable snapshot
  (`begin_writer`, the write(fn) lambda), committed or rolled back as a whole.
- **Savepoints are not supported on SWMRStore / OLTPStore for now** (decided 2026-12-12).
  Today a savepoint is a committed snapshot of the memory store's history (`marks`,
  `savepoints` in `Storage::Impl`), and ROLLBACK TO branches from it; SWMR has one writable
  snapshot per transaction and no branching inside it. On those stores SAVEPOINT, RELEASE
  and ROLLBACK TO fail with 0A000 (feature_not_supported); the memory store keeps them.
  Later: an undo log of the transaction's container changes kept by the SQL layer.
- **The cache becomes real.** SWMR's block cache (A3, one per store, one thread since S5.1)
  is split per NUMA node (P3, Q1 decided).
- **IO** is the store's: io_uring on the owning worker (S5.2), with its write-back and
  readahead.
- **Order (proposed).** P1 step 2 is written against the operations both stores share
  (open a committed snapshot, one writable snapshot per transaction). The switch itself
  comes after P1 and before P3, so that P3 and P4 are built on the real store.

### P0's steps (2026-12-12)

The two stores share the snapshots' container interfaces (`IROStoreSnapshotCtrOps`,
`IROStoreWritableSnapshotCtrOps`; `find` and `create` over them). They differ in what a
statement may hold: the memory store gives any number of writable branches, so every
statement, a SELECT or a SET too, runs in one; SWMR has one writer at a time and read-only
snapshots of committed states.

1. **P0.1: reads apart from writes, on the memory store.** A statement that does not write
   runs on the committed snapshot (`master()`; SWMR's `open()`), its containers found
   there; the writer is begun at the first statement that may write. A transaction that
   read first and writes later is upgraded: under the `owner_` lock (until P4) no other
   commit moved the head, so the writer starts from the snapshot it read. Nothing else
   changes; the suite stays green.
   Done (2026-12-12): `Storage::begin_statement(write)` opens the view, the writer at a
   statement that may write (`may_write`), mutators begin it too (`writing()`); what a
   transaction read before its first write (a cursor) keeps reading the view to its end.
   A block that only read ends without a branch. Costs (callgrind, build/release
   sql_bench 20000, q_run): point 71898 -> 43200 (-40%: no branch for a SELECT), insert
   179405983 -> 179249430.
   **P0.1b: one writer per branch** (Q2). `Storage::Shared` holds the branches' writers;
   the first write of a transaction takes the branch (an autocommit write before it reads
   the catalog), its end releases it (ROLLBACK TO keeps it). A writer that is taken waits,
   bounded by `lock_timeout` and `statement_timeout` (55P03); one held by a session of the
   same thread is 40P01 at once (it would wait forever). The writer begins on the
   branch's head, not on the transaction's earlier view: other writers' rows committed
   since are written on, none lost; their DDL since is 40001 (the session's catalog is
   older). msqld's `owner_` still serializes its transactions (until P4: its wait moves to
   the writer's queue, the readers stop waiting). Open: `Shared`'s branch counting and
   committed catalog are not yet guarded for sessions of different threads running at
   once (P4's workers). Costs (callgrind, build/release sql_bench 20000, q_run): point
   43200 -> 43672, insert 179249430 -> 179308442 (+0.03%).
   **OLTPStore first (2026-12-12, the user's).** The OLTP store's history is ephemeral and
   not seen outside: one linear branch, its old snapshots reclaimed when no reader holds
   them. It is the simplest store under SQL, and P0.2-P0.3 are done for it first. SWMR's
   and the memory store's histories and branches get an SQL API later (as Noms gives
   access to its history and branches), not part of P0.
   - **Kinds.** `Storage` keeps the memory store (an in-memory database, a memory store's
     image file) and gains the OLTP store: `Database::open(path, StoreKind::oltp)` creates
     a new file as an OLTP store; an existing file is opened as the kind it is
     (`is_oltp_store`, `is_memory_store`). msqld's `--store=oltp|memory` (oltp the default
     for a new file).
   - **Reads.** A statement or transaction reads `open()`'s snapshot of the head, held to
     its end (P0.1); nothing is counted or dropped by `Storage` (the store's QUEUE
     reclaims).
   - **Writes.** The branch's writer (P0.1b) begins the store's writer
     (`store::internal::begin`); COMMIT is `store::internal::commit` with a durable
     consistency point (the store synchronous: PostgreSQL's `synchronous_commit = on`),
     ROLLBACK and a failed commit are `store::internal::rollback`. One process holds the
     file (the store's own lock).
   - **No savepoints** (decided 2026-12-12): SAVEPOINT is `0A000` ("savepoints are not
     supported by this database's store"), the block aborted; ROLLBACK TO and RELEASE then
     find no savepoint (`3B001`, PostgreSQL's).
   - **CHECKPOINT and close.** CHECKPOINT flushes (a consistency point if the head is not
     one); a database's end closes the store. No image is written: the file is the store.
   - **Sizes.** `pg_relation_size` walks the containers' blocks in the snapshot read (in
     a transaction that wrote: the committed state; the writer's own blocks are not
     inspected).
   - **Tests.** `MEMORIA_SQL_STORE=oltp` makes `Database::open()` (no path) an OLTP store
     in a file of its own under `TMPDIR`, removed at its end: the SQL unit tests and the
     msqld suites run on OLTP that way, as ctest entries of their own (label `oltp`); the
     cases of savepoints (`[savepoints]`) and of sessions in two threads (`[threads]`: the
     store is one thread's) are left out there.
   - **Done (2026-12-12), the engine's part:** `Storage` over the OLTP store
     (`Database::open(path, StoreKind::oltp)`, a file's kind found at its open), the
     ctest entry `oltp.sql` (the SQL unit tests, 116 cases), the test "a database in an
     OLTP store (P0)". Found on the way: a session's PREPARE'd or server-named statements
     owned the session that kept them, so neither ended (an in-memory session's memory
     at every msqld connection; a file database not written at its end without
     `close()`): a statement's state now points to its session, its `Statement` owns it.
   - **Done (2026-12-12), msqld's part:** `--store oltp|memory` (oltp the default for a new
     `--db` file); msqld.protocol runs on it (a new test: commits kept after `kill -9`;
     the NOTIFY case's savepoint answers 0A000 there); the checkpoint-interval case and
     the psql demo (savepoints) run with `--store memory`.
   - **Costs (P0.4, 2026-12-12).** Instructions (callgrind, build/release sql_bench 20000,
     q_run): point 44770 memory, 51822 OLTP (+16%: the head's snapshot opened at each
     statement); insert 179255991 memory, 182166285 OLTP (+1.6%). (Memory's point was 43672
     at P0.1b: the difference is glibc's heap state, `malloc_consolidate` and
     `_int_malloc`, the other functions' costs equal.) Latency (release msqld, psql, one
     connection, 1000 autocommit inserts, ext4 on the 970 Pro): 5.33 ms a durable
     OLTP commit, 0.125 ms a memory store's (not durable). A durable commit is the
     device's flush: group commit is P4's writer queue.
2. **P0.2: a store interface under `Storage`.** Open a read snapshot, begin a writer, commit,
   roll back, the head's id, save, pack; savepoints only where the store has them.
   `Storage` holds snapshots by the common interfaces. The memory store is its first
   implementation.
3. **P0.3: SWMRStore / OLTPStore.** Created and opened (a file's kind found at the open: a
   memory store's image is read as before); a commit is durable (OLTPStore's QUEUE mode);
   CHECKPOINT is a flush; SAVEPOINT, RELEASE, ROLLBACK TO are 0A000. msqld's option
   `--store=oltp|memory` (oltp the default for a new file). The msqld suite runs on both.
4. **P0.4: costs.** A point query and an insert on OLTPStore against the memory store, as
   instruction counts and as latency of a durable commit.

## P1. The database split: a shared core, a session object (prerequisite)

`sql::Database` becomes two things:

- **The core**, shared by all workers: the store, the catalog (as immutable versions, P2), the
  session registry, the server-wide settings.
- **A session**, owned by one worker at a time and moved with its task: its settings and SET
  LOCAL bookkeeping, savepoint snapshots, named and prepared statements, cursors, portals, its
  temporary schema, its registry entry, its notifications' inbox.

The engine's statement runs against (core, session) instead of reading `Engine` fields that
belong to whichever session's state is swapped in. `with_settings`, `set_detached` and
`set_implicit_block` go: a statement beside another session's transaction is simply another
session's statement on its own snapshot (P3). This is worth doing on one thread first: it
removes the swap, the class of Q-R26/Q-R27 bugs, and the `detached` special cases.

### P1's inventory and steps (2026-12-12)

The session's state today, by where it is:

| Where | Core (shared) | Session |
|---|---|---|
| `Engine` (database.cpp) | `st` (Storage), `registry`, `server_files`, `closed` | `settings`, `identity_stale`, `cursors`, `prepared`, `session` (its registry entry), NOTIFY's `notes`/`listens`/`sp_notify`, `sp_cursors`, COPY FREEZE's subtransactions, `txn_settings`, `sp_settings`, SET LOCAL's `local_saved`/`local_search_path`, `txn_queried`, `checkpoint_pending`, `txn_now`, `interrupt` |
| `Storage::Impl` (storage.cpp) | `store`; the committed catalog (`tables`, `indexes`, `views`, `externals`, `schemas`, `next_ctr`); the OIDs (`pg_of`, `rid_of`, `key_oids`) | the transaction's writable snapshot `snp` and the containers opened on it (`heaps`, `clustereds`, `objects`, `names`, `depends`); the catalog as the transaction changed it; `path`, `txn_path`, `sp_paths`, `temp`, `settings`; `explicit_`, `aborted_` |
| msqld's `Session` (server.cpp) | `Server::owner_` (the lock) | `settings` swapped in by `with_settings`, `set_detached`, `set_implicit_block` |

The catalog is the hard part: a transaction changes `tables` and the others in place, and
its rollback restores them. Another session's statement must not see them. So P1 and P2 meet
here: the session's catalog is a copy-on-write version over the committed one.

Steps, each with the suite green:

1. **`sql::Database` as a session handle over a shared core.** `Database::open` makes the core
   and its first session. `Database::session()` makes another session over the same core.
   The `Engine` fields above move to `SessionState`.
2. **Storage's session part.** `Storage` splits into `StorageCore` (the store and the
   committed catalog) and `StorageSession`. A session's statements use their own
   `StorageSession`: its search path, temporary schema, transaction, snapshot and containers.
   The committed catalog is read through the session, as `shared_ptr` to an immutable map,
   and changed copy-on-write in a transaction. The core's catalog is replaced at commit. This
   is P2's version in its simplest form.
3. **msqld: one `sql::Database` session per connection.** `with_settings`, `set_detached`
   and `set_implicit_block` go away. The `owner_` lock stays (one writing transaction at a
   time, as today) until P4. A statement of a session not holding it reads the committed
   catalog and snapshot.
   Done (2026-12-12): each connection's `sql::Database` is `Database::session()` of the
   server's; `with_settings` and `set_detached` are gone. `set_implicit_block` stays: it is
   the engine's implicit block for the statements a server runs without its lock (SET
   LOCAL's WARNING in an extended batch), not a swap. Found on the way: a statement that
   writes nothing (SET, LISTEN) committed its unchanged branch, which moved the master
   under another session's open transaction; the catalog relations (pg_class...) read the
   storage they were attached to, the first session's; a block that only read left its
   savepoints' snapshots in the store's history and file; a commit dropped the old master
   under another session's branch (now dropped when that branch ends).
   Found in step 2's survey:
   - **Reading beside the writer works in the memory store.** `IMemoryStore::master()` gives
     a read-only snapshot. A reader holds it while the writer's branch commits and becomes
     master. The old master's `drop()` frees its blocks only when no snapshot holds them.
   - **`Table` is not immutable today.** `next_rowid` (a heap's next RID, a clustered
     table's count) is a field of the catalog's `Table`, changed by each insert. Sessions
     sharing `Table` objects would share it, and a rollback reloads it. **(proposed)** The
     counter moves out of the catalog, into the core, per table container: the next RID is
     the store's (`next_rid()` of the heap on the writer's snapshot). The catalog's `Table`
     becomes immutable within a version.
   - **The catalog reloads on rollback** (`m.load()` reads every object). With versions, a
     rollback goes back to the committed version's maps; no reload. A session sees another's
     committed DDL by a shared catalog version number: a new statement outside a transaction
     takes the latest version. A data-only commit does not change the version.
   - **The externals** (pg_catalog's relations, `attach_catalog_relations`) belong to the
     core and are made once.
4. **Tests.**
   - Q-R26/Q-R27's cases (SET LOCAL and settings across sessions) keep passing.
   - A new law: two sessions' settings, search paths, temporary schemas, prepared statements
     and cursors never see each other's.
   - Costs: a point query's instruction count before and after (the session indirection).
   Done (2026-12-12): Q-R26/Q-R27's cases pass (msqld.protocol); the law is the unit test
   "sessions keep their own state when interleaved (P1 step 4)": three sessions, 600 random
   steps over settings, search paths, prepared statements, temporary tables, cursors and
   channels, each checked against a model of the session alone (one shared session in
   their place fails it at once). Costs (callgrind, build/release sql_bench 20000, q_run),
   point 71898 before step 2c and 71898 after step 3 (a +436 of step 3 found and removed;
   not measured before 2a, whose change is off its path), insert-select 673384485 ->
   673368040 (2a), insert 179173873 -> 179405983 (2c to 3, +0.13%).

## P2. The catalog as immutable versions

The catalog a statement binds against is a version: immutable, reference-counted, shared
across workers. DDL (on the writer, P4) builds the next version and publishes it at commit; a
worker's statement takes the latest published version at its start. Plans already rebind on a
version change (`Prepared::version`); that check stays, against the version's number.

### P2, as built (2026-12-12)

- **A version** (`Catalog` in storage.cpp): the tables, indexes, views, schemas, the next
  container's number, the PostgreSQL OIDs. Published as `std::shared_ptr<const Catalog>`
  in the store's shared state (`std::atomic<std::shared_ptr>`: workers on other threads
  take it), with its number (`generation`, atomic).
- **A session reads the version it took** (`cat()`). Before, each session had its own
  copy of the catalog, every table copied, and copied it again from the committed one at
  each refresh and rollback; now taking a version is a pointer's copy.
- **A transaction's DDL changes its draft** (`wcat()`): the version's maps copied, its
  tables shared; a table changed is copied first (`wtable`: an index's unique key, a
  rename, a first large value). The draft is published at the commit (`keep_committed`)
  and dropped at a rollback (`restore_committed` takes the published version).
- **What is not a version's**: a table's row estimate (`size_hint`, a `RowEstimate`:
  relaxed atomic, changed through a published table by any session; an update lost to a
  race is an estimate's error, no locked instruction).
- **A table's first large value** makes its large-value table, a change of the draft; a
  plan bound before it reads the draft's table (`large_of`, a lookup only with a draft).
- **Test**: `sql: the catalog as immutable versions (P2)`: a transaction keeps its version
  across another's DDL; DDL rolled back is seen by no one; a first large value rolled back
  is made again by the next. Both stores.
- **Cost** (callgrind, sql_bench 20000, q_run): point memory 43741 -> 44781, OLTP 39569 ->
  39839 (the same calls; the difference is glibc's `_int_malloc` in another heap state);
  insert memory 179255568 -> 179337981, OLTP 182370369 -> 182426869 (+0.05%: the
  estimate's atomic).

## P3. Reads off the writer: snapshots on any worker

A read-only statement (an autocommit SELECT, a READ ONLY transaction) runs on the session's
worker against a committed snapshot. With one serial writer, a read-only transaction on a
committed snapshot sees a prefix of the serial order, so it is serializable without locks.

Memory is bound to processors (NUMA): for some cores a block's memory is remote. So a read
runs where its blocks are, and a task is bound to processors by its data. Decided by the
user (2026-12-12): the **domain** is a NUMA node; branch blocks may be replicated across
domains; the binding of tasks to domains is dynamic.

- **Domains: the machine's topology, or the administrator's** (decided 2026-12-12). A
  domain is a set of cores and the memory node(s) its cache and its workers' heaps take
  memory from.
  - *Discovered* at the start from the machine's NUMA configuration: the nodes of
    `/sys/devices/system/node/node*/` (`cpulist`, `distance`), restricted to the cores the
    process may run on (`sched_getaffinity`, the cgroup's cpuset). No libnuma or hwloc
    needed; one node or no NUMA information gives one domain of all the allowed cores.
  - *Given* instead by the administrator: a list of clusters, each its cores and its memory
    node, e.g. `domains = "0-7@0; 8-15@0; 16-23@1; 24-31@1"`. So a domain may be smaller
    than a node (an L3 complex: the two 8-core CCDs of a Ryzen 5950X share one node and two
    L3s) or group nodes. **(proposed)** The syntax, a server option and a configuration
    file's key.
  - *Changed at run time* (**proposed**: an administrative command, e.g.
    `SELECT msql_set_domains('...')`, a superuser's): the workers are rebound
    (`pthread_setaffinity_np`; a worker keeps its thread and its fibers, only its cores and
    domain change, between two of its tasks); a domain that is gone stops taking new blocks,
    its homes are dropped (its cache generation bumped), and its cache is freed by the epochs
    as its last readers end. Blocks already loaded stay where their memory is until evicted.
  - *Checked*: every worker's core in exactly one domain, the cores allowed to the process,
    the memory nodes existing; a wrong configuration is refused with a message naming the
    core or node (the configuration in force stays). The domains in force are shown by a
    view (**proposed** `msql_domains`: domain, cores, memory node, workers, cache size, hits,
    misses, replicated branches).
- **A cache per domain.** Each NUMA node has one block cache, its memory on that node,
  shared by the node's workers. A hit reads with no atomics and no locks: blocks are
  immutable once committed (CoW), and their memory is reclaimed by epochs (a worker
  announces its epoch once per statement; an evicted block is freed when every worker of the
  domain has passed the epoch of its eviction). Replacement is CLOCK with the reference
  bit set approximately (not on every hit). **(proposed)**
- **Branches are replicated, leaves are not.** A miss on a branch block that another domain
  holds copies it from there (a memcpy of remote memory, cheaper than IO): the upper levels
  of the trees live in every domain. A miss on a leaf is not copied: it is read from the
  device into the domain's cache, or, when the leaf is live in another domain's cache, the
  task goes there (below).
- **What the locality is of.** Successive snapshots share almost all their blocks (CoW):
  an autocommit statement takes a new snapshot, so the locality is the data's, not the
  snapshot's. Two keys:
  - a **snapshot's home**: a read-only transaction, a cursor, a portal keep reading their
    snapshot in the domain of their first read, while that domain's cache is alive for it;
  - a **container's home**: the domain whose cache holds most of a container's (a table's,
    an index's) leaves, by the leaf misses and hits each domain counts per container. A new
    statement goes to the home of the container it reads most (its plan names them).
- **Dynamic binding.** Homes are kept in a directory (container or snapshot -> domain, with
  the domain's cache generation): a home whose domain evicted the container's leaves, or
  whose domain is overloaded beyond the balancer's threshold, is dropped, and the next
  statement's domain becomes the home. The unit that moves is a statement, handed over as a
  task between workers (fibers do not move between threads). Within the chosen domain the
  session's own worker is preferred, then the least loaded one.
- **Block ids and reuse.** A block id is reused only after every snapshot that could see it
  is released; a reuse bumps its generation, so a stale cache entry in any domain is never
  matched.
- **The writer** lives on a worker of its own domain. The blocks it writes are in that
  domain's cache; other domains take branches by replication and leaves by reading or by
  sending the task there.

### P3's inventory and steps (2026-12-12, proposed)

**What ties a store's reads to one thread today** (S5 D0-D4 of docs/swmr-aio-design.md:
one thread per store, its fibers, no locks, no atomics):
- the block cache (`BlockCache`, stores/common/block_cache.cpp): a plain hash map, a CLOCK
  ring, plain pin counts, fiber wait lists for loading entries;
- the placement cache (`BlockPlacementCache`): written by readers and by the writer;
- the history: `history_mutex_`/`writer_mutex_` are fiber mutexes, descriptors' counts are
  plain ints (only `uses_` is atomic); reclamation (`oldest_live_sequence`, young blocks,
  R6's `forget_blocks`/`hold_blocks`) assumes the writer and the readers share a thread;
- the IO path: the ring and the scheduler are per thread, `IoQueue` is unlocked;
- per snapshot: the container instance pool, `CtrSharedPtr`, `PageShared` counts (plain).

**Recommendation: shared-nothing first, a shared domain cache second.** A worker that
reads gets a *read context* of its own on the store: its own block cache, placement
cache, ring and fibers, exactly today's single-thread code. What crosses threads is small
and explicit:
- **published heads**: the writer publishes each commit's head (sequence, root block
  position) to an atomic slot; a worker opens a read-only snapshot from it in its context;
- **the oldest live sequence**: each read context publishes the oldest sequence it
  reads (an atomic per context); the writer's reclamation takes their minimum with its own
  (`oldest_live_sequence`), so a block is freed and reused only after every context let go
  of every snapshot that could see it;
- **freed positions**: a position the writer frees and may reuse is announced with the
  commit sequence that freed it; a context drops that position from its caches before it
  opens a snapshot of that sequence or later (R6 across threads). With the minimum above,
  a context never reads a reused position through an older snapshot.

So a hit costs what it costs now (no atomics); a miss reads the device in the worker's
ring. The cost is memory: a block hot on N workers is cached N times. Then the domain cache
(the decided P3 above) replaces the per-worker caches of one NUMA node by one shared cache
with epoch reclamation, and branches are replicated across domains.

**Steps.**
- **P3.1** The store's cross-thread surface: published heads, per-context oldest sequence,
  the freed-positions log; a `ReadContext` opened on a worker thread (its cache, ring,
  placement cache). Law tests: a reader thread over a writer committing and freeing (the
  values read are the snapshot's; no reused block read; reclamation waits for the slowest
  context). TSan clean.
- **P3.1 as built (2026-12-12).**
  - **The hub** (`OLTPReaderHub`, stores/include/memoria/store/swmr/common/oltp_reader_hub.hpp):
    the published head (sequence, superblock position, file size), the contexts' slots
    (`oldest`: the oldest sequence a context may read, `followed`: the head it follows),
    the freed log. A std mutex and seq_cst atomics; the only state shared by threads.
  - **The writer** (`IOLTPStore::reader_hub()`, made at the first ask): publishes each
    consistency point in `do_commit` (durable by then: `do_prepare` wrote its header);
    `collect_releasable_evictions` takes the least announcement with the history's oldest;
    `forget_blocks` logs the positions it gives back, by the head's sequence, while a
    context exists (no cost without one: a null check).
  - **A context** (`open_oltp_read_context(hub, params)`, `IOLTPReadContext`): an
    inspection open of the store's file on its own thread (no file lock, its own cache and
    ring), following the published heads (`follow_consistency_point`: a descriptor
    attached as a commit attaches one; old heads go when no snapshot holds them). Its
    `open()`: announce `min(snapshots in use, published head)`, check the head is still
    the published one (else again), drop the freed log's positions since the head
    followed, follow, open. `release()` announces the snapshots in use only. The file's
    header is not trusted for the head: it may name a consistency point not published
    yet, or one rolled back; the published one is followed.
  - **A store of branches** (SWMR's block counters, 2026-12-15, docs/sql-branches-design.md
    5.0) has the same contexts: the hub publishes every branch's head at a point,
    `open(branch)` opens one; an announcement is the exact set of sequences (the least is
    still QUEUE's), and the COUNTERS writer's `prepare_eviction` keeps a snapshot announced
    or published. A context's store reads no history container and no counters.
  - **Why it is safe.** A block is reused only past every announcement and the writer's
    own last consistency point: a head a context announced and every snapshot it keeps
    are read whole. A position reused was logged with the head's sequence at its release;
    a context drops it before it opens a later head, so its cache never serves an old block
    for a new one. A context reads only consistency points: their blocks are on the device
    (no dirty block of the writer's cache is reached), and young blocks (born and freed
    between consistency points) are never in one.
  - **Tests** (tests/unit/oltp_read_context_test.cpp, `[read-context]`): a reader thread
    (synchronous and on its thread's ring) over a writer rewriting every leaf 60 times in a
    file bounded at 16 MiB (so positions are reused): every snapshot is one commit's, heads
    do not go back, a commit without a consistency point is not seen; a kept snapshot holds
    its six versions' blocks in the writer's queue (1064 blocks, 179 after its release) and
    reads them from the device unchanged (caches bound at 0). Mutations checked: without
    the announcements the queue holds 179 (the law fails); without the freed log's drops a
    reader reads a snapshot of two commits. TSan clean.
  - **Cost.** Without contexts the writer's path is unchanged (OLTP point 39839 -> 39672,
    insert 182426869 -> 182533625: noise). A context's `open()`: the hub's mutex once, two
    seq_cst stores, and on a new head the freed log's runs and a superblock read.
  - **Not yet**: SWMR (COUNTERS reclamation) and the memory store have no contexts; a
    context does not see commits made without a consistency point (P4's group commit makes
    every durable commit one).
- **P3.2** The engine: a read-only statement (autocommit SELECT, READ ONLY transaction) runs
  on a `Storage` session bound to the worker's read context; the catalog version (P2) is
  taken there. msqld with N worker threads: sessions placed round-robin (P5's balancer
  later), writes handed to the writer's thread (P4's queue).
- **P3.2 as built (2026-12-12).**
  - **The engine** (dsl-engine/sql/lib/storage.cpp). The thread that opens a database in an
    OLTP store is its home: it writes, commits, makes durable. A session used on another
    thread reads through that thread's read context (P3.1; `thread_local`, one per store,
    made at the first read, its head opened once per published head and shared by the
    thread's sessions). Every check is `std::this_thread::get_id() == home` (and none for a
    memory store); a write there (`acquire_writer`, `writer`, CHECKPOINT) is `0A000`.
  - **The catalog and the head together.** The hub's head is published inside the commit,
    before its catalog version (`keep_committed`). A commit that changed the catalog sets
    `catalog_changing` around both; a reader takes `catalog`, then the head, then
    `catalog` again, none of them while it is set, and retries until the two reads agree
    (`remote_pair`). `refresh()` adopts the version with the head; `open_view()` uses the
    head refresh took. Mutation checked: the head read alone (no pairing) fails the engine
    test 3 of 3 runs ("Container type mismatch": a catalog of one commit over the blocks of
    another), and msqld's test ends the connection.
  - **What crosses threads**: `SessionEntry` (pg_stat_activity, NOTIFY's inbox) has a
    mutex, the registry too; a wake is called outside the entries' locks; `ended` and the
    session count are atomic. A catalog version carries its number (`Catalog::generation`,
    set before it is published, `Shared::generation` after): a session made on another
    thread while a version was published took the new version with the old number, and its
    next write failed with 40001.
  - **msqld** (`--threads N`, an OLTP store): the home thread accepts and places each
    connection round-robin (`Server::place`; P5's balancer later); its socket is made on its
    thread. A message runs there when the session is `portable()` (no transaction, no
    temporary schema) and it reads only: a Query of one SELECT, SHOW, EXPLAIN or SET (parsed
    once, the statements handed on), an Execute of such a portal, the extended protocol's
    other messages; a read there opens no implicit transaction block (a write later in the
    batch opens it at home). Every other message runs on the home thread on the session's
    own fiber there (a writer is its fiber's; made at the first hop, an 8 MB stack), the
    session's fiber waiting (`run_at`); the socket's reads and writes go back to the
    session's thread (`Session::io`), so a COPY or a large result works from either. A
    NOTIFY's wake is posted to the session's thread, checked against its life. The server
    keeps each thread's sessions on that thread (`local_`), a process id's thread under a
    mutex (a CancelRequest's), and stops each thread's sessions on it. Each other thread
    lets its stale heads go every second (`release_thread_reads`) and closes its contexts
    at the stop. With the memory store every connection is the home thread's.
  - **Found on the way** (both older than P3.2, made frequent by it): a DML statement
    described at a Bind (`describe_dml`) ran outside a statement anchor and measured its
    stack from another fiber's statement: a 54001, swallowed, left it with no parameters
    ("bind message supplies 1 parameters, but prepared statement requires 0"); a session's
    user or search path set (every msqld session sets its user) made its next commit
    publish a catalog version, failing the others' writes with 40001 (`Storage::rebind`).
  - **Tests.** Engine: three reader threads over a writer updating every row and adding
    columns, creating and dropping a table (every read one commit's, heads never back, a
    write there 0A000); a user or search path set is no catalog change. msqld: the protocol
    suite on four threads (`msqld.protocol_threads`); readers on other threads (autocommit,
    prepared, in a block) beside a writer with DDL. TSan clean (engine test, the suite on
    four threads).
  - **Measured** (release msqld, `--db` on the 970 Pro's ext4, pgbench, 100k rows, point SELECT by
    key, `-M prepared`, 16 clients): 60238 tps on one thread, 200912 on 4, 316266 on 8,
    515691 on 16 (32 clients); the simple protocol (32 clients) 19409 -> 130348 on 8. Four
    SELECTs and an UPDATE (32 clients): 1541 -> 2262 (the writer and its group commit bound
    it). Instructions (callgrind, sql_bench 20000, q_run): OLTP point 39672 -> 39989 (the
    session entry's lock twice a statement, the thread checks), insert 182533625 ->
    182433917; memory point 44781 -> 44087.
  - **Not yet**: a statement of a portal suspended inside a transaction, cursors, temporary
    tables and every write stay at home; the per-thread caches are separate (P3.3).
- **P3.3** The domain cache: one cache per NUMA node shared by its workers, epochs for
  reclamation, CLOCK with approximate reference bits; branches replicated across domains.
  Instruction counts of a hit before and after.
- **P3.3's inventory and steps (2026-12-12, proposed).**
  - *What a reader holds.* A read context's blocks are pinned by its snapshots' pages
    (`CachePin`), and a thread's head snapshot lives across statements (P3.2 shares it).
    So a block's memory is held for as long as a snapshot is, not for a statement: an
    epoch announced per statement does not bound it.
  - *Revised* (the "no atomics on a hit" above was a proposal): **two levels**. The
    thread's cache (today's `BlockCache`) stays the first: its hit is unchanged, no
    atomics, no locks. The domain's cache is the second, shared by the domain's threads:
    a first-level miss copies the block from it (its shard's mutex, a memcpy of a few
    KiB: hundreds of nanoseconds against a device read), or reads the device and puts the
    validated bytes there. Copies in and out: nothing of the second level is referenced
    outside its lock, so it needs no epochs and no pins. The first level can then be
    small: a block hot on N threads is N small copies plus one in the domain.
  - *Freed positions.* A position the writer gives back is dropped from the domain's
    cache once per head, before any context of the domain follows that head
    (`sync(hub, head)`: the freed log's runs since the last head synced). A context on an
    older head never reads such a position (its announcement holds what it can see), so it
    cannot put old bytes back after the drop.
  - *Domains.* Step one: a domain per NUMA node, from `/sys/devices/system/node` (one
    domain without it), a context's domain the node of the core it was opened on. The
    administrator's domains, their change at run time and `msql_domains` come later (P3.4
    with the homes).
  - **P3.3a** `DomainCache` (stores/common): sharded by position, a byte bound, CLOCK per
    shard, `get(pos, span) -> bool`, `put(pos, bytes)`, `drop(runs)`, stats. Laws: D1 a get
    returns the bytes last put for the position unless dropped since; D2 resident bytes <=
    bound; D3 a drop removes every block overlapping the runs. Tests, threads, TSan.
  - **P3.3b** Read contexts over it: the first level's miss path asks the second (only the
    miss path changes), the hub keeps the domains' caches, a context syncs before it
    follows. Tests: the read-context laws with a small first level (positions reused;
    without the sync a reader reads another block's bytes).
  - **P3.3c** Costs: a first-level hit's instructions before and after (unchanged), a
    second-level hit against a device read, msqld's point reads with small first levels.
- **P3.3a-c as built (2026-12-12).**
  - `DomainCache` (stores/include/memoria/store/device/domain_cache.hpp,
    stores/common/domain_cache.cpp): 64 shards, each a mutex, a map, a CLOCK ring and its
    share of the bound; copies in and out; `drop(from, to)` probes each size class's
    aligned positions. Laws D1-D3 against a model (20000 random operations, evictions and
    drops), threads (6 threads put, get and drop: no torn or foreign block, the bound
    kept). TSan clean.
  - **Simpler than proposed:** no per-domain sync of the freed log. The writer drops the
    positions it gives back from every domain's cache in `log_freed` (its thread, before
    it can write them again, before a later head is published); a domain counts as a
    reader (`has_readers()`), so the writer gives positions back through the log while
    one exists. A domain that no context uses for a while needs nothing (a sync would have
    kept the log back to it).
  - `BlockCache::set_domain`: a miss takes the domain's copy (the store's validator is not
    run again on it, the call's validator is), else reads the device and puts the validated
    bytes; a prefetch takes the domain's copy at once. The hit path is unchanged.
  - Read contexts: `SWMRParams::domain_cache_size` (0: none); the hub keeps one cache per
    NUMA node (`/sys/devices/system/node`, the node of the core the context is opened on).
    The SQL engine's contexts: 32 MiB of their own, 512 MiB a domain
    (`MEMORIA_SQL_READER_CACHE`, `MEMORIA_SQL_DOMAIN_CACHE` override).
  - **Tests:** three readers with 64 KiB of their own over a writer reusing positions: every
    snapshot one commit's, the domain's cache serves misses. Mutation checked: without the
    writer's drops a reader reads another block's bytes ("while reading node ..."). TSan
    clean.
  - **Measured** (release msqld `--threads 8`, 3M rows of 3 columns in a 535 MB file on
    the 970 Pro's ext4, pgbench point SELECT, 32 clients, the second 10 s; the machine was shared with
    another build, so compare the rows, not the earlier sections):

    | own cache a thread | domain cache | tps | RSS |
    |---|---|---|---|
    | 256 MiB | none | 112190 | 2.3 GB |
    | 16 MiB | none | 61377 | 0.5 GB |
    | 4 MiB | 1 GiB | 187843 | 0.9 GB |
    | 16 MiB | 1 GiB | 188041 | 1.0 GB |
    | 32 MiB | 512 MiB | 188856 | 1.1 GB |
    | 64 MiB | 1 GiB | 193891 | 1.4 GB |

  - **Not yet:** domains given by the administrator, their change at run time,
    `msql_domains`; a domain's memory on its node (allocation is first-touch); branches
    copied from another domain's cache.
- **P3.4a as built (2026-12-12): domains given, changed, listed.**
  - `runtimes/reactor/include/memoria/reactor/domains.hpp`: `discover_topology()` (the
    process's affinity, each core's node from `/sys/devices/system/node`, the L3 groups from
    `cpu*/cache/index3/shared_cpu_list`; no libnuma), `make_domains(spec, topology)` for
    `numa` (a domain per node), `l3` (a domain per L3; `numa` without L3 information) and
    the administrator's `CORES@NODE; ...` (Linux's lists, `@NODE` optional when the cores
    are of one node), `pin_current_thread`. Every refusal names the core or the node: not
    one the process may run on, in two domains, a node that does not exist, cores of two
    nodes without `@NODE`, an empty domain. `describe_domains` gives a list
    `make_domains` takes back.
  - msqld `--domains` (default `numa`): thread i on domain i mod their number, bound to
    its cores; its read contexts take the domain's cache (`store::set_current_domain`: a
    key per change of the domains, so a change makes new caches). The topology is read
    once, before a thread is bound (a bound thread's affinity is its domain's).
  - `SELECT msql_set_domains('...')`: the threads bound again, each thread's contexts
    take the new domain's cache at their next open (`ThreadReader` reopens when the
    thread's domain changed); the hub keeps its domains weakly, so a domain no context uses
    is gone. A refused list changes nothing (22023 with the message). Without a server:
    0A000.
  - `pg_catalog.msql_domains(domain, cores, node, threads, cache_bound, cache_bytes,
    cache_blocks, cache_hits, cache_misses)`; the cache columns NULL until a context
    of the domain made it.
  - **Found on the way (P3.2's):** with the OLTP store and threads, an INSERT waiting for
    the writer behind another session's transaction was sometimes written at SIGTERM (the
    client got nothing): the stop closed the sessions thread by thread, the holder's
    rollback came before the waiter's thread was reached, and a cancel asked before the
    statement waited ended nothing once the writer was free. Now the stop cancels every
    thread's sessions before it closes any, a statement cancelled before it writes does not
    take the writer (57014, consumed), a statement the stop cancelled ends with FATAL
    57P01, and the sessions whose statements do not end are cut after 2 s. Reproduced
    (msqld's Q-R16 test, `--threads 4`, three loops on two cores: 4-22 failures of 25),
    none after.
  - **Tests:** CPU lists and the domains on synthetic topologies (a 5950X, two nodes with
    part of the cores allowed), every refusal's message; a read context moved to another
    domain takes its cache and the old one is gone; msqld: `--domains` refused with the
    core, `msql_domains` with two domains of four threads and their caches used,
    `msql_set_domains('numa')` and reads after it, a refused change changes nothing.
- **P3.4b** Homes and dynamic binding (container's and snapshot's homes, the directory).
  **Deferred (2026-12-13) until a machine with several memory nodes.** On one node a
  home can at best give back what one domain gives: release msqld `--threads 8`, the 3M-row
  file of P3.3, pgbench point SELECT, 32 clients, 16 MiB own caches, the second 10 s:

  | domains | domain cache | tps | RSS |
  |---|---|---|---|
  | `numa` (one) | 1 GiB | 284424 | 1.0 GB |
  | `l3` (two CCDs) | 1 GiB each | 286744 | 1.5 GB |
  | `numa` (one) | 768 MiB | 292388 | 1.0 GB |
  | `l3` (two CCDs) | 384 MiB each | 102554 | 1.3 GB |

  An L3's domain is no faster than the node's when both hold the data (the domain cache is
  DRAM either way), and two domains of half the memory each hold half as much. Homes would
  partition the data between the two to make up for it: never past one domain of all the
  memory, and with a hand-over a statement. So on one node the domains stay `numa`; the
  homes, and the Locality law, wait for several nodes (an emulation by numactl or fake NUMA
  has no remote memory's cost to measure).

## P4. The writer: a dedicated worker and a queue

One worker owns the store and runs every transaction that writes, one at a time. Sessions
reach it through a queue.

- An autocommit statement that writes is handed to the writer as a task. It runs there and
  comes back with its result.
- An explicit transaction that is not READ ONLY is handed to the writer at its first
  statement **(proposed)**. Its session stays there until COMMIT or ROLLBACK and comes back
  idle. This keeps today's semantics: one read-write transaction at a time, serializable.
  An optimistic mode is a later option: run the transaction on its snapshot and hand it to
  the writer only at its first write, failing with 40001 if the head moved past its
  snapshot. It is not done now.
- The queue replaces `Server::owner_` and its condition variable. `lock_timeout` and
  `statement_timeout` become deadlines on the queued task; a cancel removes the task from the
  queue.
- DDL, CHECKPOINT and the temporary schemas' writes are writer tasks too.

### P4, as built for the OLTP store (2026-12-12): group commit, no database lock

The user's model (Q2): one writer per branch, the others wait; readers read the last
committed snapshot and never wait. On the OLTP store msqld's `owner_` is gone; the writer
is waited for in `Storage`, commits are grouped. The memory store keeps `owner_` for now.

- **No database lock.** A msqld session marks its transaction (`held`) and takes nothing
  of the server's. A statement that writes takes the branch's writer (P0.1b), waiting as
  a fiber: `lock_timeout` 55P03, `statement_timeout` 57014, a CancelRequest 57014 (the
  session's interrupt), a server stopping FATAL 57P01; pg_stat_activity shows the wait
  (`wait_event_type` Lock).
- **Group commit.** A commit that changed rows only is made without a consistency point;
  the session waits until one covers it. The first waiter flushes for all: with other
  sessions open it first sleeps (50 µs steps, the reactor taking their statements) while
  commits keep coming, at most `commit_delay` (2 ms), until none came for a tenth of it;
  alone it flushes at once. A commit that changed the catalog is a consistency point at
  once.
- **Readers read the durable snapshot.** The flusher reads the head before its flush and
  publishes it after (`durable_view`): a commit is seen by the others once durable, the
  catalog published is never ahead of it. A writer begins on the head.
- **The thread's statements run one at a time.** A statement's state is the thread's
  (`thread_local`: the stack anchor, the catalog's session, the float digits), and the
  store suspends a statement's fiber inside its reads. So the outermost `StackAnchor`
  takes the thread's statement lock (a fiber mutex, its holder by fiber id), and a
  statement lets the others run only where it suspends on purpose (`StackSuspend`: the
  waits for the writer and for durability, CHECKPOINT's flush, COPY's client), the
  thread's statement state kept aside. Without it 32 writers failed with 54001 (one
  statement measured its stack from another fiber's anchor). The cost of a point query
  is unchanged.
- **Found on the way:** a Statement owned its session through its state; PREPARE's
  statements held their session for good (fixed in P0).
- **Measured** (release msqld, `--db` on ext4 on the 970 Pro, psql clients each
  sending 3200/N autocommit INSERTs):

  | clients | commits/s | a commit (ms) |
  |---|---|---|
  | 1 | 217 | 4.60 |
  | 8 | 1238 | 6.46 |
  | 32 | 3184 | 10.05 |

  Without grouping: 226-228 commits/s at 1, 8 and 32 clients. One client pays the
  window's tail once a commit (4.43 -> 4.60 ms: msqld's own session counts as another).
  Instructions (callgrind, sql_bench 20000, q_run): OLTP point 51822 -> 39569 (the
  durable snapshot shared, no `open()` a statement), insert 182166285 -> 182370369;
  memory point 44770 -> 43741, insert 179255991 -> 179255568.
- **Open.** A flush holds the store's writer mutex for its I/O: writers arriving during it
  wait (the group is made between flushes). A long write transaction delays the
  durability of the commits before it (no flush while a writer is open). The memory
  store's msqld still serializes transactions with `owner_`.

## P5. The balancer and admission control

- **Placement.** A new connection goes to one of the non-writer workers, chosen by power of
  two choices: two workers drawn at random, the less loaded one wins. This needs no global
  lock, tolerates stale load figures, and does not herd connections onto one worker.
- **Load.** A worker publishes its load once per event-loop iteration: the length of its ready
  queue and an EWMA of its busy fraction (time in tasks over wall time). Fibers waiting on IO
  are not load: that is the point of the model.
- **Rebalancing.** When the busiest worker's load exceeds the idlest one's by a threshold, an
  idle session moves: its task is handed over between two statements.
- **Domains first.** A statement's domain comes from its homes (P3); the balancer then picks
  a worker in that domain (the session's own when its load allows). Domains' loads are
  compared before workers': a home in an overloaded domain is dropped (P3's dynamic binding).
- **Admission.** Each worker caps the statements it runs at once. Above the cap, a statement
  waits in the session's queue, not inside the engine, so that thousands of sessions do not
  evict each other's blocks. IO depth per device stays the IO queue's (io-stack Q4).

### P4's open problem: a durable commit waits for another session's writer (2026-12-17)

Found by the CRM's tests (decline-reqinfo, offer-c5: 120 s hangs, then the client pool
exhausted). A commit of rows only releases the branch's writer and waits in `wait_durable`;
its flusher's `flush()` takes the store's `writer_mutex_`, held by any open writable
snapshot. So a durable COMMIT waits for the end of another session's open write
transaction, and when that session waits for something the first one holds until its
COMMIT returns (a transaction's advisory lock), neither ends:

1. A: BEGIN; `pg_advisory_xact_lock(k)`; INSERT; COMMIT: the store commit, the branch's
   writer released, A waits to be durable.
2. B: BEGIN; INSERT (the branch's writer, the store's writer snapshot); then
   `pg_advisory_xact_lock(k)`: waits for A.
3. A's flush waits for B's writer snapshot.

The deadlock check sees advisory waits only. Not fixed: the ways out change the commit's
contract (a transaction's locks released before it is durable, as PostgreSQL's
synchronous_commit = off; a consistency point of the committed head while a writer is open;
the writer held until durable, losing group commit). To be decided.

`msqld --no-sync` (2026-12-17, for measurements; PostgreSQL's fsync = off) has no such
wait: the stores are opened without fdatasync and FUA writes (`SWMRParams::no_sync`); a
commit of rows only is made without a consistency point and its head published to the
readers in memory (`durable_view`, as SWMRStore's own `open()` reads the history's head),
the next consistency point (the server's checkpoint, `--checkpoint-interval`; DDL) writing
the heads. The readers of other threads (`OLTPReaderHub`'s contexts) open the published
consistency points only, a commit's blocks reaching the file at its `flush_data()`: on a
server of several threads each commit is a consistency point (no device flush), made while
the session still holds the writer. No commit is durable.

### P5's inventory and steps (2026-12-13, proposed)

**What there is.** msqld `--threads N` places connections round-robin over every thread,
the home thread among them (P3.2); a session stays on its thread for good. The home thread
also runs every write and every transaction block of every session, so its load is not
its sessions'. The reactor measures nothing (`withTime` is a no-op); a thread's statements
run one at a time (P4's statement lock), several are in flight only while suspended (I/O,
the writer, durability).

- **P5a Load.** Each reactor publishes its busy fraction: the time of the event loop's
  iterations that worked over wall time, an EWMA over about 100 ms, as one relaxed atomic
  (permille) written once a millisecond at most; a clock read per iteration that worked.
  msqld's `pg_catalog.msql_workers(cpu, domain, sessions, busy, running, queued)`. Cost: a
  point query's instructions before and after (callgrind, the read path's probe) and
  pgbench's tps.
- **P5b Placement.** A new connection goes to the least loaded thread: its sessions, a
  thread fully busy counting as two more; the home thread is one like the others, its busy
  fraction counting the writes. The count is taken at the choice (a burst sees its own
  places). **Changed from the proposal:** two random choices left 3 to 6 sessions a thread
  for 33 connections over 8 threads, the busiest bounding pgbench (-5%); a scan of all
  the threads is a few dozen relaxed loads a connection. A busy fraction alone is stale
  for a burst: the connections made right after a load all fled the home thread, which
  then had none (-12%).
- **P5c Admission.** A thread runs at most `--max-active` statements at once (its own,
  not the writes it hands home); above it a message waits in a FIFO of fibers before it
  starts, not inside the engine, so thousands of sessions do not evict each other's blocks
  from the thread's cache. `msql_workers.queued` shows it. Default from a measurement
  (512 clients over data bigger than the thread's cache, with and without a cap).
- **P5a-c as built (2026-12-13).**
  - Reactor (P5a): `Reactor::busy()`, `Application::busy(cpu)`: the iterations that
    worked are timed by the cycle counter (rdtsc, read once an iteration, its end the next
    one's start; an idle sleep starts the next anew), a window of 1 ms (its ticks measured
    against steady_clock each window) folded into an EWMA of 100 ms, published as permille
    with its time; a reader decays a stale value as an idle loop would (a loop asleep
    publishes nothing). **Cost:** with a steady_clock read an iteration msqld spent 1400-1600
    more instructions a point query (the idle spin's iterations read it too); with rdtsc
    +180-500 of 60000 (`perf stat -e instructions:u` of msqld over 640000 pgbench point
    SELECTs, 8 threads, 32 clients; run-to-run spread about 300); tps unchanged (404-421k
    either binary).
  - Placement (P5b): as above, the least loaded thread, its count taken at the choice.
  - Admission (P5c): `--max-active N` (0, the default: no cap). A thread's Query or Execute
    of a session with no transaction waits for a place (a FIFO of tickets on the thread);
    a session in a transaction does not wait (a statement with a place may be waiting for
    the writer that session holds). **Measured:** 512 clients of point SELECTs over the 3M
    rows (16 MiB own caches, a 256 MiB domain cache, 8 threads): 134806 tps without a cap,
    132813 with 4, 136407 with 16 (32 clients: 139367). A point query touches a few blocks
    and rarely suspends, so the concurrency does not evict; no cap by default, the option
    stays for long reads.
  - Connections (X-R7, docs/system-review.md): `--max-connections N` (default 100, as
    PostgreSQL's `max_connections`; `SHOW max_connections`). A connection past N is
    refused at its startup with 53300 "sorry, too many clients already", before it
    authenticates, so the server does not run out of descriptors. Each session holds a
    socket, and each thread's read context holds a file per database.
  - `pg_catalog.msql_workers(cpu, domain, home, sessions, busy, running, queued)`.
  - **Found on the way (P3.2's):** a NOTIFY from another thread whose wake ran while the
    listener was busy after its ReadyForQuery (before it read again) waited for the
    listener's next statement; now a session becoming idle sends what came
    (`Settings::has_notifications`, a flag read without the lock).
  - **Tests:** the reactor's busy scenario (a fiber computing 500 ms: > 800 permille, an
    idle CPU < 200, 600 ms after: < 200); msqld: 9 connections over 4 threads, none above
    4, one home row; `--max-active 1`: a statement waiting for a place (running 1, queued 1)
    runs after the one holding it, in order; `--max-active -1` refused.
  - **Added by P-R1/P-R2** (docs/parallelism-review.md): a cancel or the stop ends a wait for
    a place; `--client-check-interval` (ms, default 1000; PostgreSQL's
    `client_connection_check_interval`, off there by default): each thread looks whether
    the clients of its sessions running or waiting are still there (POLLRDHUP) and cancels
    the statements of those gone (thousands of UPDATEs of gone clients queued for the
    writer, each run after the holder, starved the live writer).
- **P5d Rebalancing.** A session moves between two of its messages, when it has no
  transaction (`portable()`) and its thread's busy fraction exceeds the least busy
  thread's by a threshold (0.2, at most one move a thread per 10 ms): its socket is
  registered with the other thread's reactor and its loop goes on there (the session's
  object is the server's, not a fiber's stack; `where_`, the NOTIFY wake and the cancel
  follow it). Laws: no session moves during a statement or a transaction; with skewed
  load (a few sessions running long reads on one thread) the busy fractions converge
  within the threshold; Q-R26/Q-R27's cross-session tests on moving sessions.

- **P5d as built (2026-12-13): reads moved, not sockets; off by default.**
  - **Simpler than proposed:** a session's socket stays on its thread; its reads run where
    `Server::rebalance` says, on its fiber there (`Session::at(cpu, fn)`, the home fiber
    generalized; socket IO hops back as for the home thread). Each thread's ticker counts
    an epoch every 100 ms; a session looks again once an epoch: back on its own thread when
    that is no busier (5%), else on the idlest thread when its current one is busier by
    20%, one session leaving a thread an epoch. Sessions with a transaction run at home
    as before and never move. `msqld --rebalance true`, `msql_workers.moves`,
    `msql_backend_thread()` (the thread running the statement).
  - **Measured, and why it is off:** 16 clients of point SELECTs beside 3 of a 3M-row
    `generate_series` count, 8 threads: 153651 and 161194 tps of point reads (0.104 and
    0.099 ms) with it, 223280 and 233538 (0.072 and 0.069 ms) without; the counts too (25
    and 24 against 34 and 35 a second); 460 moves in 10 s. A hop a message (two messages
    and two fiber switches) costs more than the queue it avoids, and the moved sessions
    load the thread they go to. Uniform point load: no moves; 62196 instructions a query
    with it, 61462 without (P3.4: 60992; three runs each). What would pay is moving the
    socket and the session (no hop a message), which needs the reactor's socket to give
    its fd back and the TLS and HTTP streams to move; deferred until a workload asks for
    it. P6's yields serve the latency case (a long statement's neighbours) directly.
  - **Tests:** with `--rebalance true` the reads of a thread's sessions running counts
    run on other threads and `moves` counts them (mutation: off fails both checks); a
    transaction's statements on the home thread; reads back on the own thread when it is
    idle.

## P6. Long statements yield

Scheduling is cooperative. A statement yields periodically at the points where it already
polls its interrupt (`Ctx::poll_interrupt`): every so many rows or every so many
microseconds, whichever comes first. This relies on the code being cooperative and correct;
a loop without a poll is a bug, to be found by a latency test (below). Since a yield lets the
worker's other sessions run in the middle of a statement, P1's isolation of session state is
a precondition.

### P6, as built (2026-12-13)

- `sql::set_statement_slice(slice, yield)`: at its polls (`Ctx::poll_interrupt`, every 1024
  rows) a statement that ran longer than the slice calls `yield` inside a `StackSuspend`
  (the thread's statement lock released, its statement state kept aside), then goes on.
  Its snapshot stays safe: another statement of the thread opening a newer head keeps the
  older announced (the context announces the oldest in use, P3.1). Off (0) by default;
  msqld `--statement-slice` (us, default 500).
- **Found on the way:** a yield alone did not help much (one thread, a long count beside a
  point client: p99 73 ms): the event loop polls I/O every 32 iterations, so the sessions
  whose sockets became ready were seen only many yields later. msqld's `yield` calls
  `Reactor::poll_io_soon()` first (the next iteration polls).
- **Measured** (release msqld, a client looping a count over 3M `generate_series` rows
  beside a client of point SELECTs, pgbench's per-transaction log):

  | threads | slice | point p50 | p99 | max | counts/s |
  |---|---|---|---|---|---|
  | 1 | none | 49 us | 85259 us | 169405 us | 12.8 |
  | 1 | 2000 us | 8091 us | 10264 us | 12318 us | 12.4 |
  | 1 | 1000 us | 4083 us | 5193 us | 6720 us | 12.7 |
  | 1 | 500 us | 2086 us | 2669 us | 4716 us | 12.7 |
  | 8 (16 point, 3 count clients) | none | 57 us | 163 us | 293390 us | 34.0 |
  | 8 (16 point, 3 count clients) | 500 us | 59 us | 212 us | 22381 us | 33.2 |

  A point query beside a long one waits about four slices (its Bind, Execute and Sync are
  three messages, and a session yields between two of its messages). The long statement
  loses nothing measurable. Uniform point load: 60679-61415 instructions a query against
  61475-62719 before (three runs each; a point query rarely reaches a poll's clock read).
- **Test:** two sessions in fibers of one thread over an OLTP store: with a 500 us slice
  five point reads end while a 20M-row count runs, without one at most one does; the
  count's result with 100 us yields is the one without.

## P7. Mechanisms across workers

- **NOTIFY.** The registry maps a pid to its worker. A delivery is a message to that worker,
  which puts the notification in the session's inbox and wakes its notifier fiber (as since
  Q-R26).
- **pg_stat_activity.** Each worker keeps its sessions' entries. A read asks every worker for
  a copy as messages and merges them; it is a snapshot that is not atomic across workers, as
  PostgreSQL's is not.
- **Cancel.** A cancel finds the pid's worker and sends the request there. A queued writer
  task is removed from the queue; a running statement's interrupt is set by the worker
  that runs it.
- **The cache** across workers: a cache per NUMA node (P3).

### P7, as built (2026-12-13)

Each mechanism was built with the step that needed it:

- **NOTIFY** (P3.2): the registry's entries are locked; a delivery calls the session's
  wake, which posts to its thread (`run_at_async`, guarded by the session's `alive_`); a
  session becoming idle sends what came while it was busy (P5a-c's fix).
- **pg_stat_activity** (P3.2): the entries are the engine's, each under its mutex; a read
  copies them (not atomic across sessions, as PostgreSQL's is not).
- **Cancel** (P3.2): `where_` maps a pid to its thread; the request hops there and sets
  the running statement's interrupt (a writer's wait ends with 57014); the server's stop
  cancels every thread's sessions before it closes any (P3.4a's fix).
- **The cache** (P3.3): a domain's cache under the read contexts' own.
- There is no writer queue (P4 as built: a statement waits for the branch's writer in the
  store), so nothing is removed from one.
- **Law: serial equivalence** (`msqld_test.py` `serial_equivalence`, `--threads 4`): 6
  writers of transfers between 20 accounts (a fifth rolled back; each logs its transfer
  numbered max + 1 in its transaction) beside 4 readers checking every read sees a
  committed state (the sum kept, the log never shrinking); the logged transfers replayed
  in their order on the initial balances give the final ones. **Found on the way:** no
  `serial`/`bigserial` and no sequences (`CREATE SEQUENCE`, `nextval`): a PostgreSQL gap,
  outside this plan.
- **Law: no cross-session state** across threads: the whole protocol suite runs on 4
  threads (`msqld.protocol_threads`, Q-R26 and Q-R27's tests among them).

## Laws and tests

- **Serial equivalence.** A randomized workload over N workers (reads, writes, DDL) gives
  results equal to the same transactions run in their commit order on one thread. Read-only
  transactions see a committed prefix.
- **No cross-session state.** Q-R26 and Q-R27's cross-session tests run on many workers.
- **Yield latency.** With a CPU-heavy statement on a worker, the p99 latency of point
  queries on that worker stays under a bound.
- **Balance.** With skewed connection arrival, the workers' busy fractions converge within
  the threshold. No session moves during a statement.
- **Costs** are stated as instruction counts per point query before and after each stage
  (docs/packed-performance.md's rule): the hand-over, a cache hit, a branch replicated from
  another domain, a leaf miss.
- **Locality.** On a machine with several NUMA nodes (or one emulated by numactl), a point
  workload over tables bigger than one domain's cache reads its leaves from remote memory in
  less than a bound's fraction of the reads once the homes have settled.

## Stages

1. P1, the database split, on one thread, with the full suite green.
   Then P0, the switch to SWMRStore / OLTPStore (no savepoints there yet).
2. P2, catalog versions.
3. P4, the writer as a worker and the queue (still one reader worker).
4. P3, reads on any worker: caches per NUMA node, branches replicated, dynamic homes.
5. P5, the balancer and admission.
6. P6, yield points and the latency test.
7. P7, mechanisms across workers.
8. Measurements: pgbench-like point workloads, scaling from 1 to N workers, tail latency.

## Open questions (for the user)

- **Q1. The block cache across workers.** Decided (2026-12-12): a cache per NUMA node,
  branches replicated across nodes, tasks bound to nodes dynamically (P3).
- **Q2. Explicit read-write transactions.** Decided (2026-12-12): SWMR's model. One writer
  per branch (the memory store's branches each have theirs, SWMR has one): a transaction
  that writes holds its branch from its first write to its end, another that would write
  waits; a reading transaction reads the last committed snapshot of its branch, as at its
  start, and does not wait (P0.1b).
- **Q3. Accepting connections.** One acceptor that places connections, or one listening
  socket per worker (SO_REUSEPORT) with the balancer only rebalancing.
