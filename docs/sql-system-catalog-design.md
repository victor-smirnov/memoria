# The system catalog as a database of its own

Status: draft, 2026-12-11. The user's direction: the engine grows toward a full server, and
its system catalog will move to a database of its own, which may live on another disk. For
now the catalog stays in the transactional domain of the sessions' data. A known problem
follows (section 4), to be fixed later.

## 1. Now

- A database is one Memoria store. The catalog is three containers of that store:
  - `Objects`: the objects' documents by RID;
  - `Names`: an object's name to its RID;
  - `Depends`: the references.

  Tables' heaps and indexes are containers of the same store, which the objects name by bare
  numbers (`ObjDoc::containers`). (docs/sql-tables-design.md T7, T-c1.)
- `Storage::Impl` holds both:
  - the catalog's containers, its in-memory maps (`tables`, `views`, `indexes`, `schemas`)
    and the OIDs;
  - the data's containers (`heaps`, `clustereds`).

  One snapshot (`snp`) writes both, so a DDL statement and its data commit as one.
- The session's state is the process's only:
  - `Database::Settings`: the search path, the settings, cursors, prepared statements and
    the temporary schema;
  - msqld's `Session`.

  No session is written anywhere. `pg_stat_activity` reads the process's registry
  (section 3). msqld serves one database.

## 2. The target

- **System database.** It is a store of its own, which may be on another device. It holds:
  - the catalog of every database the server serves: their objects, names, references and
    OIDs; the roles; the tablespaces;
  - the registry of live sessions (section 3).
- **Data stores.** They hold only data containers: heaps, clustered tables, indexes, large
  values. An object refers to its container by `(store, container)`, where `store` is the
  data store's ID in the system database.
- **Commit across both.** A DDL statement writes both stores. The commit point is the
  system database's commit, which records the data store's committed snapshot (its ID). On
  open, a data store is read at the snapshot the catalog names: a newer one, committed but
  not recorded, is a rolled-back transaction. This needs no two-phase commit, only the order
  "data first, catalog second".

## 3. Sessions: in the process's memory

Decided 2026-12-11 (the user: "пусть пока что живет в памяти процесса, не проблема, если
NOTIFY работает"): the registry of live sessions is the process's, not the catalog's.
- A session is registered when it starts (msqld's connection, an embedded `Database`) and
  leaves the registry with its last reference.
- What reads the registry:
  - LISTEN/NOTIFY (docs/sql-notify-design.md), where it is the delivery's list;
  - `pg_stat_activity` and `pg_backend_pid()` (done 2026-12-11, section 3.1);
  - `pg_cancel_backend` and `pg_terminate_backend` (done 2026-12-13,
    docs/parallelism-review.md P-R10): a pid not registered is no session (false, a
    WARNING); a terminate's timeout waits for the pid to leave the registry;
  - later: the garbage collector of temporary schemas. A temporary schema of no registered
    session is garbage. After a restart none is registered, so every `pg_temp_*` is
    garbage.
- A session registers at its first statement (embedded) or at its start (msqld's
  `set_session`).
- Registration writes nothing, so a new session never waits for a writer. The problem the
  catalog's registry would have had (section 4) does not arise while the registry is in
  memory.

### 3.1. pg_stat_activity

A session's registry entry keeps, besides LISTEN's channels:
- `state`: `active` while a statement runs; after it `idle`, `idle in transaction` or
  `idle in transaction (aborted)`;
- `query`: the running or the last statement's text;
- `backend_start`, `xact_start` (NULL outside a transaction), `query_start`, `state_change`;
- `usename` and `application_name`.

Costs: an entry is updated as each statement starts and ends. That is two reads of the
wall clock and a copy of the statement's text. The user and application_name are taken
from the settings only after the settings change (`Engine::identity_stale`). `msql -f`
with 20 000 × `SELECT 1` under callgrind: 2 604 139 452 → 2 609 780 075 instructions,
+282 a statement (+0.2%). Without the flag it was +3 440, because the two settings were
looked up on every statement.

The view's other columns:
- `datid`, `datname`, `usesysid` and `backend_type` ("client backend") are constant;
- `client_addr`, `backend_xid` and `backend_xmin` are NULL text, because there is no
  `inet` or `xid` type;
- `leader_pid`, `client_hostname`, `client_port`, the wait events and `query_id` are NULL.

A deviation: in msqld one session's open transaction holds the database, so no other
session reads the view while it is open (55P03 after `lock_timeout`). The `idle in
transaction` states are therefore seen by no one but the session itself. They become
visible to others with the parallel sessions.

## 4. The interim

While the system database is the same store, in the same transactional domain, the catalog's
own writes (DDL) are the database's transactions, as now. A registry of sessions in the
catalog would make a session's start a write transaction: a new session would wait for an
open writer's end. The user accepted that problem for later; the registry in memory (section
3) avoids it for now.

## 5. Preparing the engine (stages)

- **SC1. The boundary.** A `Catalog` class takes the catalog's part of `Storage::Impl`:
  - its containers;
  - the maps;
  - the OIDs;
  - `load()`, `add_object`, `remove_object` and `name_doc`;
  - the temporary schema's liveness.

  Each of them goes behind the catalog's own transaction handle, which is the data's
  snapshot for now. `Storage` keeps the data containers and asks `Catalog` for what a
  container is. No change of behaviour. This is the larger stage.
- **SC2. Container references with a store.** Each `ObjDoc::containers` entry becomes
  `(store, container)`, with store 0 for "this store". The file format version is raised,
  and an older file is read as store 0.
- **SC3. Sessions.** The process's registry (section 3), with LISTEN/NOTIFY first; then
  `pg_stat_activity` (done, 3.1).
- **Later, not in these stages:** the system database as a store of its own, the commit
  across both stores (section 2), the server's garbage collector, the fix of section 4.

## 6. Laws and tests

- **SC1.** Every SQL test passes unchanged: the boundary moves code only.
- **SC2.**
  - A file of the old format opens and reads as before.
  - Every container an object refers to exists in its store, checked after every DDL test.
- **SC3.**
  - A session is in the registry from its start to its end.
  - NOTIFY's laws: docs/sql-notify-design.md.
  - A new session starts while another's write transaction is open.
  - `pg_stat_activity`: a session sees itself `active` with its `xact_start` in a
    transaction; another's last statement, user and application_name, `idle`; an ended
    session gone (tests/msqld/msqld_test.py, `stat_activity`).
