# msqld: the cluster's system database, logins and roles

Status: built (CL1–CL8), 2026-12-17; drafted 2026-12-16. The user's decisions (after G16, docs/sql-pg-gaps-design.md):
(1) a user who is no role logs in as the bootstrap superuser only under an msqld option;
(2) the cluster gets a system database, roles become the cluster's; (3) CONNECT is checked
at login; (4) login rules as PostgreSQL's pg_hba.conf; (5) predefined roles and
`aclexplode`; (6) the embedded engine stays without authentication. Commits across the
system database and a database use the stores' two-phase commit (prepare, commit), as
docs/sql-system-catalog-design.md section 2 sketches.

## 1. Now

- `msqld --data DIR` serves the databases `DIR/*.mdb` (docs/msqld-databases-design.md D1).
  There is no cluster store: the directory is the list of databases.
- A role is an object of a database's catalog (G7, R1): a role made in one database is not
  another's. Owners, ACL items, default privileges, policies and memberships refer to roles
  by their RIDs in that catalog.
- A login (msqld/server.cpp): the user's role in the database it names, authenticated by the
  role's password or `--passwords`, then LOGIN, VALID UNTIL, CONNECTION LIMIT. A user that is
  no role of the database is the bootstrap superuser (OID 10). On a loopback address with no
  `--passwords`, every user is trusted, so any name is a superuser.
- The database's CONNECT privilege is kept (its ACL in its own store) but not checked.
- `GRANT ... ON DATABASE` names only the current database (another one's ACL is not
  reachable).

## 2. Decisions

### C1. The system database

`DIR/global/catalog.mdb`, an OLTP store, made with the directory (an empty directory, or
one of databases made before this design, section 5). It is no database a client connects
to and no `*.mdb` of `DIR` (the list of databases stays the directory's, D1). It holds:

- the roles (pg_authid) and their memberships (pg_auth_members);
- per database, by its OID (D2: the OID stays in the database's own store): its owner, its
  ACL (pg_database.datacl), CONNECTION LIMIT, ALLOW_CONNECTIONS, IS_TEMPLATE, and the
  settings of `ALTER DATABASE ... SET` and `ALTER ROLE ... [IN DATABASE ...] SET`
  (pg_db_role_setting);
- the commits it decided (C3): a database's OID and its snapshot's sequence number.

The catalog code is the engine's own (Objects, Names, documents; kinds `role` and
`database`), so the system database is read by datascope and `msql` as any store.

Why a store and not a file: its writes are transactional with the database's (C3), and a
role is then what PostgreSQL's is: one object, shared by every database.

### C2. Roles are the cluster's

`Storage` reads roles through a source: its own catalog (the embedded engine, `msql FILE`,
`msqld --db FILE`: one database, its roles as now) or the cluster's (`msqld --data`).
`role`, `role_by_rid`, `roles`, `create_role`, `replace_role`, `drop_role` keep their
signatures; the binder, the checks (G7b2) and RLS (G16) do not see the difference.

- A role's RID is the system database's. A database's owners, ACL items, default
  privileges and policies refer to those RIDs (they never refer to a database's own role
  any more, section 5).
- A session reads the cluster at its transaction's snapshot of the system database, taken
  with the database's. The cluster's catalog is kept in memory as a database's is (P2's
  catalog versions): a statement's checks cost what they do now.
- The bootstrap superuser is a stored role now: OID 10, made with the cluster, named by
  `msqld --superuser NAME` at its making (`postgres` by default; initdb's `-U`).
- A database opened outside msqld (`msql FILE`, datascope) has no roles; its owners are
  shown as their OIDs, as PostgreSQL shows an ACL's dropped grantee.

### C3. A transaction that writes both: two-phase commit

A role's statements (CREATE / ALTER / DROP ROLE, GRANT / REVOKE role, a database's
attributes) write the system database; most transactions write their database only and
commit as now.

- The system database has one writer. A session takes it at its first write there and keeps
  it to its transaction's end; another session's role statement waits for it (`lock_timeout`,
  55P03), as for a database's writer.
- The commit (changed at CL3, 2026-12-16: the system database is the participant, the
  database records the decision; the first draft had them the other way round):
  1. the system database's writer is **prepared** in two phases (CL2): a consistency
     point marked with the transaction's ID, its high half the database's OID;
  2. the database's writer **commits** durably (a consistency point), its database object
     recording the mark (`twophase`): this is the decision;
  3. the system database's writer commits (no further IO).
  Why this way: a two-phase prepare needs its writer's parent to be the store's last
  consistency point (CL2: an abort must lose nothing but the transaction). The system
  database's commits all change its catalog, so each is a consistency point and the
  condition always holds; a database's head is mostly not one (P4: rows are committed
  without a point and made durable by the group's), and flushing before every writer
  would cost every commit.
- A failure before 2: both roll back (the system database's rollback after a prepare
  invalidates its header slot, CL2). A crash between 1 and 2: the system database reopens
  in doubt, its mark not recorded in the database: abort. A crash after 2: the reopen keeps
  it. One mark is recorded per database, the last: the system database has one writer, so
  its head's mark is always the newest prepare, and a later decision of the same database
  needs a later prepare (which replaces the mark).
- msqld opens the databases, then the system database with a resolver
  (`SWMRParams::resolve_in_doubt`): the mark's database, its recorded mark equal: keep.
- Savepoints: role statements write the system database's catalog. An OLTP store keeps no
  inverses of a catalog's changes (F4: DDL after a savepoint cannot be rolled back to it),
  so `ROLLBACK TO` a savepoint made before a role statement of the transaction is refused
  (0A000), as a database's DDL is; a savepoint after them rolls back the database only.
- Shared references (pg_shdepend's job): DROP ROLE in one database checks the others'
  committed catalogs (msqld asks each hosted database: owned objects, ACL items, default
  privileges, policies), PostgreSQL's DETAIL "N objects in database x" for another
  database's. A transaction of another database that newly refers to a role (an owner, a
  grant, a policy) checks at its commit that the role is still in the system database's
  last commit, else 40001 (a concurrent DROP ROLE): no reference outlives its role.

Needed from the stores (CL2): a prepared snapshot that survives a crash **in doubt**.
Now a prepare with a consistency point writes the header as a commit's, and `commit` only
publishes the head in memory: after a crash the prepared snapshot opens as committed, and
nothing can abort it (a defect for two-phase commit; the user, 2026-12-16). The fix:
- Every store can roll back its last consistency point (CP1 to CP2), the OLTP store too.
  SWMR keeps CP2 at an open (`can_rollback_last_consistency_point()`, no operation yet);
  QUEUE does not (store-spec EQ9, HT5: its queue releases a block when S <= min(head, CP1,
  readers), so CP2's blocks and superblock may be reused). That is an omission against
  SWMR (the user, 2026-12-16): EQ2's bound becomes min(head, CP2, readers) while a CP2
  exists, QUEUE keeps CP2 at an open and at a CP (HT5, EQ9 changed), and both kinds get
  the operation `rollback_last_consistency_point()` (no writer active; the newer slot
  invalidated; the store's state is CP2's). Its cost: blocks freed after CP2 wait one CP
  interval longer (a synchronous store: one commit), measured in CL2.
- A two-phase prepare (not write()'s ordinary one) is a consistency point whose parent is
  a consistency point (an asynchronous store flushes first), so the rollback returns to
  exactly its parent; its header carries a mark, the transaction's ID.
- `open` of a store whose head is marked opens it in doubt: readers see the parent; the
  store reports the mark; `resolve(commit)` makes the head the store's (a header without
  the mark), `resolve(abort)` is `rollback_last_consistency_point()`. No writer begins
  before the resolution.
- A participant without a coordinator (a store opened by `msql FILE`, datascope) presumes
  abort for a reader; only a writable open resolves.
- msqld resolves its databases at the start: recorded in the system database: commit;
  absent: abort.
Crash tests, all store kinds: a two-phase prepare, a crash, a reopen in doubt, each
resolution, commits after it; an ordinary commit is never in doubt.

How (CL2, the store's side):
- Format 11: the superblock gets `prepared_mark_` (a UUID; null: none). Older files are
  refused, as at every format change; every file of format 11 was written by code that
  keeps CP2, so no flag says whether CP2 is protected.
- QUEUE: `oldest_live_sequence()` takes CP2 when there is one; a commit keeps CP2 (the
  attach shifts CP1 to CP2, as SWMR's); an open loads the other slot's snapshot as CP2
  when both slots are sound. A read context's store still keeps its CP only (it releases
  nothing). EQ7 becomes: the first commit releases the loaded entries at or before CP2.
  SWMR's CP2 is protected as it is (the history never evicts CP1 or CP2).
- `SWMRParams::rollback_last_consistency_point()`: a writable open invalidates the newer
  slot (durable) and opens the older one; with one sound slot: CONFLICT ("no previous
  consistency point"). The general operation on an open store is this open (the store's
  state is rebuilt by the open's code, as a crash's).
- `store::internal::prepare(snp, ConsistencyPoint::YES, mark)`: a two-phase prepare; its
  writer's parent must be CP1 (CONFLICT otherwise: an asynchronous store flushes before
  the writer begins), so an abort loses nothing but the transaction.
- An open of a marked head: a writable one calls `SWMRParams::resolve_in_doubt(fn)`;
  `fn(mark)` false: as `rollback_last_consistency_point()`; true: the open ends with an
  empty commit that is a consistency point without the mark (a crash before it leaves the
  head in doubt again: the resolution repeats). Without `fn`: CONFLICT ("in doubt"). An
  inspection open reads CP2 (presumed abort); without a sound CP2: CONFLICT.
  As built: a kept head needs no commit of its own; its mark stays on disk until the next
  consistency point, and an open before it asks again (the coordinator's record answers
  the same). msqld makes that point at once after a kept resolution (CL4).

### C4. Logins

The order is PostgreSQL's (ClientAuthentication, InitPostgres):

1. The rule of `pg_hba.conf` (C5) that matches the connection; none: 28000 "no pg_hba.conf
   entry for host ..., user ..., database ...".
2. Its method: `trust`, `reject`, `scram-sha-256`, `password` (a cleartext password, which
   the server checks against the role's verifier), `md5` (as PostgreSQL with a SCRAM
   verifier: SCRAM).
3. The role exists: else 28000 'role "x" does not exist'. With `msqld
   --superuser-for-unknown`, the user that is no role is the bootstrap superuser (the
   behaviour of section 1, for compatibility and simple setups); the password is then
   `--passwords`' or none (trust).
4. The database exists (3D000), ALLOW_CONNECTIONS (55000 'database "x" is not currently
   accepting connections'), CONNECT privilege (42501 'permission denied for database
   "x"', DETAIL 'User does not have CONNECT privilege.'), LOGIN, VALID UNTIL, the role's
   and the database's CONNECTION LIMIT (53300).

A superuser passes 4's privilege and limits, as in PostgreSQL.

### C5. pg_hba.conf

`DIR/pg_hba.conf` (or `msqld --hba FILE`), PostgreSQL's format: `host`, `hostssl`,
`hostnossl` lines (`local` is refused: msqld has no Unix socket); DATABASE `all`,
`sameuser`, `samerole`, names, `@file`, lists; USER `all`, names, `+role` (its members),
`@file`; ADDRESS as CIDR, `all`, `samehost`, `samenet`, a host name; METHOD and options
(C4). Read at the start and at `pg_reload_conf()` / SIGHUP; a file with an error is not
taken (the old rules stay, a LOG line says why), as PostgreSQL's. `pg_hba_file_rules`
shows the file's lines and their errors.

No file: the rules of section 1 as implicit lines (`host all all 127.0.0.1/32 trust` and
`::1/128` without `--passwords`; `scram-sha-256` with it; a non-loopback address still
needs `--passwords` or `--trust`).

### C6. Predefined roles

Made with the cluster at PostgreSQL 17's OIDs, NOLOGIN, not droppable (0A000 / 42939
"role name is reserved"): `pg_database_owner` (the current database's owner is its
member, implicitly), `pg_read_all_data` (SELECT on every table, view, sequence, USAGE on
every schema; RLS still applies), `pg_write_all_data` (INSERT, UPDATE, DELETE),
`pg_read_all_settings`, `pg_read_all_stats`, `pg_stat_scan_tables`, `pg_monitor` (member
of the three), `pg_signal_backend` (pg_cancel_backend / pg_terminate_backend of a
non-superuser's session), `pg_read_server_files`, `pg_write_server_files`,
`pg_execute_server_program` (COPY's files and programs), `pg_checkpoint` (CHECKPOINT),
`pg_maintain` (VACUUM, ANALYZE, REFRESH MATERIALIZED VIEW, REINDEX),
`pg_use_reserved_connections`, `pg_create_subscription` (no effect: no subscriptions). The
`pg_` prefix is reserved for new roles (42939). `aclexplode(aclitem[])`: PostgreSQL's
set-returning function.

### C7. The embedded engine

Unchanged (decision 6): `sql::Database` without a server keeps its roles in its catalog and
has no authentication; `SET ROLE` and `SET SESSION AUTHORIZATION` work as now.

## 3. Laws

- (L1) A role is one object: made in a session of any database, every database's sessions
  see it at their next transaction.
- (L2) A transaction that writes both stores is all or nothing, crashes included: after a
  reopen, the database has its writes exactly when the system database recorded them.
- (L3) No reference to a role outlives it: every owner, ACL item, default privilege and
  policy of every database names a role of the system database.
- (L4) A login succeeds exactly when the first matching rule's method accepts the
  credentials, the role exists (or `--superuser-for-unknown`), and C4's checks pass; each
  refusal has PostgreSQL's SQLSTATE and message.
- (L5) A predefined role grants what PostgreSQL's does and nothing more (a model of the
  privilege checks per role, as G7b2's tests).

## 4. Stages

- **CL1.** This document.
- **CL2.** The stores: CP2 kept in QUEUE and `rollback_last_consistency_point()` (both
  kinds; store-spec EQ2, EQ9, HT5 rewritten, their law tests); the two-phase prepare (its
  mark), `open` in doubt and `resolve`; crash tests over every kind; the cost of the
  later release (OLTP's durable commit probe, file size under churn). Done 2026-12-16,
  section 6.
- **CL3.** The engine: the role source (C2) and the cluster's catalog in memory; a
  `Storage` with a second participant (C3): the system database's writer, the commit's
  three steps, savepoints, the commit's check of new role references. Tested over the
  embedded engine with two stores (a test-only cluster). Done 2026-12-16, section 6.
- **CL4.** msqld: `DIR/global/catalog.mdb`, `--superuser`, the recovery of C3 at the start,
  DROP ROLE across databases, `--superuser-for-unknown`, C4's checks with CONNECT. Done 2026-12-16,
  section 6.
- **CL5.** Database attributes in the cluster: GRANT ON DATABASE of any database, ALTER
  DATABASE SET / OWNER / CONNECTION LIMIT / ALLOW_CONNECTIONS / IS_TEMPLATE, ALTER ROLE IN
  DATABASE SET, pg_db_role_setting (closes docs/msqld-databases-design.md's open question 2).
  Done 2026-12-16, section 6.
- **CL6.** pg_hba.conf (C5), pg_reload_conf, pg_hba_file_rules. Done 2026-12-16, section 6.
- **CL7.** Predefined roles and aclexplode (C6). Done 2026-12-16, section 6.
- **CL8.** A directory of databases made before: section 5. Costs (callgrind's point and
  keyed-insert on msqld's databases; a login's time), the laws' tests, PostgreSQL's
  regression files that need roles across databases (roleattributes.sql, privileges.sql's
  database parts), as built. Done 2026-12-16, section 6.

## 5. A directory made before

A `--data DIR` without `global/catalog.mdb` gets one at its first start under this
version. Its databases' own roles are taken into it: roles of one name across databases
are one role (attributes of the database first in the directory's order; a conflict is
written to stderr); each database's references are rewritten to the new RIDs in one
transaction of that database, then its own roles removed. The bootstrap superuser is the
user msqld runs `--superuser` with.

## 6. As built

### CL2 (2026-12-16)

- Format 11: `SWMRSuperblock::prepared_mark_` (a UUID after the retired counters runs; the
  description buffer 352 -> 336 bytes keeps the superblock within 4 KiB). `init_from`
  never copies it.
- QUEUE keeps CP2: `HistoryTree::oldest_live_sequence()` takes CP2, a commit no longer
  forgets it, an open loads the other slot's point as CP2 (`load_consistency_point(cp1,
  cp2)`, CP2 the parent of CP1); a read context's store keeps its point only.
- The open's choice of slot (`SWMRStoreBase::do_open_store`): the newer slot is dropped
  by `SWMRParams::rollback_last_consistency_point()` or by a decision against a marked
  head (`resolve_in_doubt`), invalidated by `invalidate_header_slot` (FUA), and the older
  opened; an inspection reads the older one of a marked head and writes nothing.
  `set_open_options(params)` carries the options into the file and device stores;
  `open_device_swmr_store(device, kind, params)` is the device stores' open with them.
- `store::internal::prepare_two_phase(writer, mark)` (`WriterAccess::prepare_two_phase`,
  `ISWMRStoreWritableSnapshot::prepare_writer_two_phase`, UNSUPPORTED by default: LMDB and
  the memory stores have none): CONFLICT unless the writer's parent is CP1; then a
  prepare with `ConsistencyPoint::YES`, the mark set on its superblock before the seal.
- Tests: tests/unit/swmr_rollback_cp_test.cpp, `[cl2]`, every kind (COW, COW_LITE, OLTP)
  over crash images: the rollback opens the previous point though commits without a point
  after the last one rewrote the store's keys, checks clean, takes commits; a second
  rollback in a row is refused; a prepared head (committed or not) is refused without a
  decision, read as its parent by an inspection, kept or dropped by the decision, the next
  point unmarked; a two-phase prepare over a head that is no point is refused. Tests that
  pinned one version held in the queue (oltp_read_context_test.cpp) and one snapshot in an
  OLTP store (store_relations_test.cpp) now say two.
- Costs (build/release, callgrind on `run_commits`, `swmr_io_bench commit oltp /dev/shm/...
  300 100 <mode> mb=64`): a point every commit 653 599 376 -> 653 949 263 (+0.05 %),
  every 10th 614 361 421 -> 614 068 098, none 605 239 066 -> 605 080 322: the release is
  the same work one point later. File size, 3000 commits of 100 keys from a 2 MiB file:
  20 MiB before and after in every mode (the queue's longer hold stays within the growth
  steps).

### CL3 (2026-12-16)

(H-R12, 2026-12-17: the embedded API's DROP ROLE asks the other databases joined to the
cluster in the process, `Storage::joined_role_references`; msqld's hook asks its hosted
databases as before.)

- `Database::open_cluster(path, decided)`: the system database (an OLTP store, made when
  there is none), opened with `SWMRParams::resolve_in_doubt(decided)` when a function is
  given (none: a head in doubt is CONFLICT, as CL2's). `Database::set_cluster(cluster)`:
  a database in a file (OLTP or SWMR) joins it, outside a transaction, before its sessions
  (`Storage::session()` gives each session a session of the cluster's). The memory store
  is refused (its commit is no durable decision). `Database::decided(mark)`: the database
  object's recorded mark (`twophase`, [hi, lo]) equals it.
- The role source (C2): `Storage::role`, `role_by_rid`, `roles`, `has_roles`,
  `create_role`, `replace_role`, `drop_role` go to the cluster's session when there is
  one; the binder, the checks and RLS are unchanged. The cluster's catalog is its
  storage's, published as any (P2): a session's statement outside a transaction takes its
  last published version (`Storage::refresh`: an atomic load, no head opened), so a role
  made in one database is seen by the others' next statements (L1). Its version bumps the
  database's (`Impl::bump`: plans bound again, the database's own catalog not marked
  changed, so its commits stay without a consistency point).
- The cluster's transaction follows the database's: begun at its first role write
  (`cluster_writing`: `begin()`, its writer taken, `lock_timeout` as the database's),
  ended by the database's end (`end_with_cluster`). A transaction with role writes and no
  writes of the database's store (`write_on` counts them; a role statement takes the
  database's writer as DDL does) commits the cluster alone, a consistency point (its
  catalog changed). One with both: C3's steps; 1 `prepare_two_phase(mark)` (the mark
  `UUID(database OID, random)`, the cluster's keys given before it), 2 the database object
  written with the mark and committed (a consistency point: its catalog changed), 3 the
  cluster's commit, 4 an empty consistency point of the cluster over the marked head, so
  a head in doubt exists only in a commit's window and a clean close leaves none. A failure
  in 1 or 2 rolls both back (the prepared writer rolled back explicitly: its slot
  invalidated). A failure in 3 after the decision: XX000 (the reopen keeps it).
- Savepoints: each savepoint keeps the count of the transaction's role writes; ROLLBACK TO
  one with role writes after it: 0A000 "rolling back role changes to a savepoint is not
  supported"; RELEASE drops the counts.
- New references (C3, L3): a commit whose catalog changed and refers to a role its
  published catalog did not (owners, ACL items, default privileges, policies; 0 and PUBLIC
  aside) takes the cluster's writer, checks each such role at its head (40001 "could not
  serialize access due to concurrent update" when one is gone) and holds it through its
  commit. A reference already there costs nothing.
- Tests: tests/unit/sql_cluster_test.cpp, `[cl3]` (8 cases): L1 across two databases and a
  session (a grant, SET ROLE, a rename, a membership, the roles gone from a database
  opened alone); L2 (BEGIN with both, ROLLBACK, an aborted block, a statement alone, a
  reopen); a crash at each step (`Database::set_two_phase_hook`, the files copied there):
  after the prepare the cluster's head is refused without a decision and dropped with the
  database's, after the decision kept at every reopen; a role statement alone never in two
  phases; one writer (55P03 / 40P01); savepoints; a reference to a role dropped meanwhile
  (40001); a memory store and a join inside a transaction refused.
- Costs (callgrind, build/release, `sql_bench 100000`, no cluster): point 14 377 917 069
  -> 14 378 237 159, keyed-insert 15 109 582 365 -> 15 109 865 852: about 3 instructions an
  execution (+0.002 %), `write_on`'s count and `end_statement`'s test of a cluster.
- Open: DROP ROLE checks this database's references only (the others': CL4); the
  cluster's PostgreSQL OIDs (pg_authid.oid) are counted apart from a database's, so a
  role's OID may equal a relation's (PostgreSQL has one counter); a database opened alone
  shows its owners' RIDs as no role (C2's "shown as their OIDs").

### CL4 (2026-12-16)

- `msqld --data DIR`: `DIR/global/catalog.mdb` opened after the databases (made with the
  directory's first start under this version), with a resolver for a head in doubt: the
  database of the mark's OID asked on its thread (`Database::decided`), its answer on
  stderr; then every database joined (`Server::join_cluster`, on its home), and each
  database hosted later (CREATE DATABASE, a branch's, a point's) at its hooks. `msqld --db
  FILE` and the embedded engine have no cluster (C7). The cluster is closed after the
  databases.
- The cluster's operations run on its thread (the main one): `Database::set_cluster_runner`
  (msqld's `on(main, fn)`); a database's session on another home hops there for each of
  them (`Storage::on_cluster`: the cluster session's writers adopted by the hop's fiber,
  W3), so the cluster's writer, its prepare and commits are its thread's; its catalog is
  read anywhere (an atomic load).
- The bootstrap superuser stays RID 0 / OID 10 (not a stored role, as C2 had it): its name
  is the cluster's (`set_cluster_superuser`, the database object's `superuser`, given by
  `--superuser NAME` when the cluster is made, `postgres` by default; a later
  `--superuser` of another name is ignored with a line on stderr). `Storage::bootstrap_name`
  is that name in a cluster (the login's, as before, elsewhere); pg_authid, pg_get_userbyid
  and the checks use it.
- Logins (C4, without pg_hba.conf: CL6): after the password, a user that is no role and
  not the bootstrap superuser's name: FATAL 28000 'role "x" does not exist', unless
  `--superuser-for-unknown` (then the bootstrap superuser, as before; every test launcher
  of msqld but tests/msqld/cluster_test.py passes it). A role without SUPERUSER needs the
  database's CONNECT (`Database::may_connect`: has_database_privilege): FATAL 42501
  'permission denied for database "x"', DETAIL 'User does not have CONNECT privilege.'.
- DROP ROLE: the cluster's writer taken first (`Storage::lock_roles`), then the database's
  dependents and the others' (`ServerHooks::role_references`: each hosted database's and
  branch's last commit, `Database::role_references`: owned objects, objects with ACL items
  of it, default privileges, policies), PostgreSQL's DETAIL line 'N objects in database
  x'. A commit elsewhere that newly refers to the role waits for that writer and then
  fails with 40001 (CL3).
- A database in a memory store, and a branch other than main, join without two phases:
  the cluster commits first, then the database (a memory store's commits are not durable;
  a resolver at the start reads the main branch's decision only).
- Tests: tests/msqld/cluster_test.py (`msqld.cluster`, four threads): the system database
  made; an unknown user refused; a role made in one database used in another (a grant, a
  login, a refused insert); CONNECT revoked and granted; DROP ROLE refused with another
  database's count; a two-phase commit from a database of another home; a rollback; a
  restart (roles, the table, logins); `--superuser-for-unknown`; `--superuser admin` at the
  making and kept after. tests/unit/sql_cluster_test.cpp: a memory store joins.
- Open: CONNECTION LIMIT counts a role's sessions of one database (PostgreSQL: the
  cluster's); a directory made before with roles in its databases (section 5, CL8): their
  own roles are no longer seen once joined.

### CL5 (2026-12-16)

- A database's attributes are a catalog object of kind `dbattr`, named by the database's OID
  (`DbAttrs`: owner, ACL, CONNECTION LIMIT, ALLOW_CONNECTIONS, IS_TEMPLATE, ALTER DATABASE
  SET's settings, ALTER ROLE ... IN DATABASE SET's by role); none stored: the defaults.
  In a cluster they are the system database's (`Storage::db_attrs`, `set_db_attrs`
  delegate as the roles' functions do, through the cluster's writer and C3's commit);
  without one (the embedded engine, `msqld --db FILE`) the database's own catalog's: the
  open question 2 of docs/msqld-databases-design.md closed for both. OID 0 holds ALTER
  ROLE ALL SET's settings. The object's owner and ACL are not loaded as an object's
  (DROP OWNED does not drop it).
- A database is an object of `owner_of`, `acl_of`, `set_owner`, `set_acl` by
  `db_rid(oid)` (its OID in a range no RID reaches, below the session store's): GRANT /
  REVOKE ON DATABASE of any of the server's databases, has_database_privilege of any,
  ALTER DATABASE OWNER TO (the owner's, who may SET ROLE the new owner and has CREATEDB;
  aclnewowner), REASSIGN OWNED (the databases a role owns), DROP OWNED (its privileges on
  them revoked; the databases are kept, as PostgreSQL's shared objects), DROP ROLE's
  DETAIL ('owner of database x', 'privileges for database x'; its settings in the
  databases dropped with it, DropSetting). The database's ACL at its database object
  (RID 1, G7b) is not read any more: a file of the embedded engine with a GRANT ON
  DATABASE made before CL5 has its defaults again.
- CREATE DATABASE: CREATEDB needed (42501 'permission denied to create database'); its
  owner the creator, or OWNER (one the creator may SET ROLE); CONNECTION LIMIT,
  ALLOW_CONNECTIONS, IS_TEMPLATE taken; a TEMPLATE not marked IS_TEMPLATE only its
  owner's or a superuser's ('permission denied to copy database'). The attributes are
  written after the server made the file, every one of them (an earlier database's of the
  same OID replaced). DROP DATABASE: the owner's; a template's refused (55000); its
  attributes removed after. RENAME: the owner's with CREATEDB. ALTER DATABASE options
  (CONNECTION LIMIT, ALLOW_CONNECTIONS, IS_TEMPLATE; 'cannot disallow connections for
  current database'), SET / RESET / SET FROM CURRENT / RESET ALL, SET TABLESPACE
  pg_default (no other): the owner's; options and settings run in a transaction block
  (PostgreSQL's), as statements (their writes committed at their end: the database
  statements ran outside the statement's begin and end before, which had nothing to
  commit).
- ALTER ROLE ... IN DATABASE d SET (was parsed and its IN DATABASE ignored), ALTER ROLE
  ALL [IN DATABASE d] SET (a superuser's; ALL IN DATABASE is ALTER DATABASE SET's row),
  SET FROM CURRENT (was a RESET). pg_db_role_setting; pg_database's datdba,
  datistemplate, datallowconn, datconnlimit, datacl from the attributes.
- A login (msqld): ALLOW_CONNECTIONS false refuses everyone (55000 'database "x" is not
  currently accepting connections'), CONNECTION LIMIT everyone but a superuser (53300
  'too many connections for database "x"', the database's other live sessions); then the
  settings, PostgreSQL's order (ALL's, the database's, the role's, the role's in the
  database; `Database::login_settings`), before the client's own parameters, a stored
  one that fails now ignored.
- Fixed on the way (CL3, CL4): a role's PostgreSQL OID was read from the database's
  catalog by the role's RID (the cluster's object's): pg_roles.oid 0, an owner's OID
  another object's. `Storage::role_oid`, `role_of_oid` read the cluster's: pg_authid,
  pg_roles, pg_user, pg_auth_members, pg_default_acl, pg_policy's roles, owners,
  pg_get_userbyid, makeaclitem, has_*_privilege by OID.
- Costs: `owner_of` and `acl_of` test the range first (one compare, a branch not taken);
  they run in privilege checks only, with roles. Callgrind, build/release, `sql_bench
  100000`, no cluster: point 14 376 789 409 -> 14 376 946 022, keyed-insert 15 108 393 319
  -> 15 108 556 081: about 1.6 instructions an execution (+0.001 %, the statement's test
  of an ALTER DATABASE that writes).
- Tests: tests/unit/sql_cluster_test.cpp [cl5] (the attributes without a cluster, across a
  reopen, a rolled back transaction, the errors, login_settings, DROP ROLE; joined: the
  cluster's, not the file's; a role's OID the cluster's); tests/msqld/cluster_test.py (a
  CREATEDB role's database, its owner seen from another database, GRANT / REVOKE CONNECT
  of it from another, has_database_privilege, the settings at a login, CONNECTION LIMIT
  with a superuser past it, ALLOW_CONNECTIONS, IS_TEMPLATE, OWNER TO with aclnewowner,
  DROP ROLE of an owner, all after a restart).
- Open: COMMENT ON DATABASE stays the database's own (pg_shdescription is shared in
  PostgreSQL); a crash between CREATE DATABASE's file and its attributes leaves the
  defaults (the bootstrap superuser its owner).

### CL6 (2026-12-16)

- `pgwire::read_hba` / `parse_hba` (dsl-engine/pgwire/hba.hpp) read PostgreSQL's format:
  fields split by blanks, `#` comments, `\` continuations, `,` lists, `"quoted"` tokens (a
  keyword quoted is a name), `include`, `include_if_exists`, `include_dir` (relative to the
  including file; ten levels, PostgreSQL's bound), `@file` lists. Each line is a rule or
  its error (PostgreSQL's messages where it has them): `local` (no Unix socket),
  `hostgssenc`, a host name as ADDRESS (no asynchronous DNS on the reactor: not
  supported, the line's error), the methods msqld has not (ident, peer, ldap, ...),
  options (`clientcert`: no client certificates). DATABASE `all`, `sameuser`, `samerole`
  (`samegroup`), `replication` (never matches: no such connections), names, `/regex`;
  USER `all`, names, `+role`, `/regex`; ADDRESS `all`, `samehost`, `samenet`
  (getifaddrs at the check), CIDR or address and mask, IPv4 and IPv6. `check_hba` is
  PostgreSQL's: the first rule whose type, address, database and user match.
- H-R14 (docs/pg-gaps-cluster-review.md): the reading is hba.c's ported, token for
  token (next_token's quotes: a quote anywhere in a token, the token a keyword unless it
  starts with one, an unclosed quote to the line's end; commas and blanks before a token
  skipped; `@file` in any field; a continuation joined without a blank; include lines of
  two fields by their first token's text), its addresses getaddrinfo's numeric ones
  (`127.1`), its checks in its order with its messages, msqld's own refusals (a host name,
  a method it has not, client certificates) after them. `local` and `hostgssenc` lines
  are rules that match nothing, with a note in pg_hba_file_rules' error column (a
  PostgreSQL file with `local all all peer` loads); `hostssl` without TLS too, as
  PostgreSQL's. `/regex` tokens are PostgreSQL's ARE (the ported engine, C collation),
  quoted or not, as hba.c's. tests/pgdiff/hbadiff.py (ctest `hbadiff`) compares both.
- msqld: `--hba FILE`, else `DIR/pg_hba.conf` when it exists. A file with an error fails
  the start ('could not load FILE: FILE:LINE: error'); `pg_reload_conf()` and SIGHUP read
  it again, a file with an error is not taken (the rules before stay, a `LOG:` line on
  stderr), as PostgreSQL's; `pg_reload_conf()` is true (PostgreSQL's: the signal sent), a
  superuser's (42501). `pg_hba_file_rules` reads the file as it is now (rule_number,
  file_name, line_number, type, database, user_name, address, netmask, auth_method,
  options, error), a superuser's view (a check of its own in the binder, `PermNeed` kind
  `S`: no grant opens it, as PostgreSQL's REVOKE ALL FROM PUBLIC).
- A login: the rule decides before the password. `reject`: 28000 'pg_hba.conf rejects
  connection for host "A", user "U", database "D", no encryption | SSL encryption'; none:
  28000 'no pg_hba.conf entry for host ...'; `trust`: in; `scram-sha-256` and `md5`:
  SCRAM against the role's password, else `--passwords`' entry (the verifiers are SCRAM's:
  PostgreSQL's md5 with a SCRAM password runs SCRAM); `password`: a cleartext password
  (AuthenticationCleartextPassword) whose SCRAM keys with the verifier's salt and
  iterations are the verifier's (scram_verify_plain_password). Then C4's checks as
  before (the role, LOGIN, CONNECT, CL5's). `+role` and `samerole` ask the database's
  session (`Database::role_member`: membership directly or not, a superuser not
  implicitly, PostgreSQL's is_member); a database that does not exist is matched by name
  with no memberships (its 3D000 after the rule's method, as before: no name told to a
  stranger; PostgreSQL's checks the database after the authentication too).
- No file: the rules before CL6 stay (a role's password, else `--passwords`' entry, else
  trust when there is no `--passwords`); C5's sketch of implicit lines was not needed: they
  would say the same. A non-loopback `--listen` needs `--passwords`, a pg_hba.conf or
  `--trust`.
- Costs: the rules are matched once a login, off the statements' path (`check_perms`
  compares one more kind, with roles only; the binder compares an external relation's name
  at its binding). A login's time (build/dev, 1000 logins of a Python client over
  loopback, trust): no file 110.3 / 110.9 us, one rule 108.8 / 111.2 us, 101 rules 110.2 /
  110.4 us: in the noise.
- Tests: tests/unit/pgwire_hba_test.cpp (fields, quotes, continuations, every error line,
  includes, @files, the nesting bound, check_hba's matches: hostssl / hostnossl,
  sameuser, samerole, +role, regexes, IPv6, an unknown peer); tests/msqld/cluster_test.py
  (the implicit rules, a file taken by pg_reload_conf: reject, no entry, password
  right and wrong, scram-sha-256 by address and mask, samerole, a database that does not
  exist; pg_hba_file_rules and its error row; a non-superuser's view and pg_reload_conf
  refused; a bad file not taken; SIGHUP; a bad file at the start; --hba FILE).
- Open: host names in ADDRESS (an asynchronous resolver); `ident`, `ldap`, client
  certificates (`cert`, `clientcert`); the other settings a reload would read
  (`--passwords` is read at the start only).

### CL7 (2026-12-16)

- The fifteen predefined roles of PostgreSQL 17 (C6), and since H-R15 PostgreSQL 18's
  pg_signal_autovacuum_worker (6392; no autovacuum here, no effect), are in every catalog's map of roles from
  its making (`predefined_roles_map`): the cluster's, and the embedded engine's own; RIDs
  `predef_rid(oid)` (`1 << 46 | oid`, a range no object's RID reaches), PostgreSQL's OIDs
  (`Storage::role_oid` and `role_of_oid` map them without the catalog), NOLOGIN;
  pg_monitor a member of pg_read_all_settings, pg_read_all_stats, pg_stat_scan_tables
  (pg_auth_members' OIDs 6311 to 6313). Nothing is written for them until a GRANT or REVOKE
  changes their members: then an object of kind `predefrole` (name class `P`, by the
  role's name) holds the members, read over the defaults at a load. A directory made
  before CL7 has them with no migration. `has_roles()` counts the roles besides them: the
  bootstrap superuser alone still skips the privilege checks.
- Reserved: `pg_` names (42939, as before), ALTER ROLE and ALTER ROLE SET and RENAME of a
  predefined role (42939 'role name "x" is reserved', 'Cannot alter reserved roles.'),
  DROP ROLE (2BP01 'cannot drop role x because it is required by the database system',
  pinned); pg_database_owner has no explicit members and is a member of none (0LP01).
- What they give (with roles; a superuser has all):
  - pg_database_owner: the current database's owner is its member, implicitly
    (`member_of`).
  - pg_read_all_data: SELECT of every relation and sequence, USAGE of every schema;
    pg_write_all_data: INSERT, UPDATE, DELETE of every relation (UPDATE of every sequence:
    nextval), USAGE of every schema; pg_maintain: MAINTAIN (REFRESH MATERIALIZED VIEW).
    `acl_mask` adds them for a relation's, a sequence's, a schema's kind (pg_class_aclmask,
    pg_namespace_aclmask), only for what the ACL does not give: has_table_privilege and
    kin answer the same. Row security still applies.
  - pg_signal_backend: pg_cancel_backend / pg_terminate_backend of a non-superuser's
    session (they had no checks before: any session signalled any). Now PostgreSQL's: a
    superuser's session only a superuser's; another, a role with its privileges or
    pg_signal_backend's (42501 with PostgreSQL's DETAILs). The session's role is its
    session_authorization.
  - pg_read_all_stats: pg_stat_activity of another role's sessions (else its identity
    alone: query '<insufficient privilege>', state and times NULL, PostgreSQL's
    HAS_PGSTAT_PERMISSIONS). usesysid is the session's role's OID (was 10 for all).
  - pg_read_server_files, pg_write_server_files: COPY FROM / TO a file where the engine
    allows files (the embedded engine's; msqld refuses them for everyone).
    pg_execute_server_program: COPY PROGRAM stays refused.
  - pg_checkpoint: CHECKPOINT (42501 'permission denied to execute CHECKPOINT command').
  - pg_read_all_settings, pg_stat_scan_tables, pg_use_reserved_connections,
    pg_create_subscription: no effect (no superuser-only settings, no such functions, no
    reserved connections, no subscriptions); pg_monitor: its three members'.
- pg_has_role of a predefined role was a superuser's answer; it is the membership now.
- `aclexplode(aclitem[])`: in FROM (a project_set, a column a call over one evaluation)
  and in a select list (a record); a row a privilege, the items in order, the privileges
  in their bits' order (PostgreSQL's); PUBLIC 0, the bootstrap superuser 10; a name that
  is no role: 42704.
- Costs: `member_of` compares one RID more; `has_roles()` compares the map's size with 15.
  Callgrind, build/release, `sql_bench 100000`, no roles: point 14 376 946 022 (CL5) ->
  14 376 938 031, keyed-insert 15 108 556 081 -> 15 108 567 520: in the noise.
- Tests: tests/unit/sql_cluster_test.cpp [cl7] (the roles and their OIDs, the refusals,
  each role's privileges by statements and by has_*_privilege, pg_database_owner by the
  database's owner, members kept across a reopen and in a cluster not the database's file,
  aclexplode); tests/msqld/cluster_test.py (pg_signal_backend across databases and
  pg_stat_activity's hidden rows).
- Open: the public schema's owner and ACL are still the bootstrap superuser's (PostgreSQL
  15's pg_database_owner's); GRANT pg_database_owner's in PostgreSQL's defaults.

- H-R15 (docs/pg-gaps-cluster-review.md):
  - a session's role for pg_cancel_backend / pg_terminate_backend and pg_stat_activity is
    the one it logged in as, as PostgreSQL's (proc->roleId, st_userid);
  - its own pid is checked like another's;
  - DROP / REASSIGN OWNED BY a predefined role is 2BP01 (pinned);
  - REFRESH, VACUUM, ANALYZE and REINDEX check the schema's USAGE first;
  - a non-superuser's write to a catalog is 42501 "permission denied for table";
  - role comments are the cluster's: a predefined role's goes in its `predefrole`
    object.

### CL8 (2026-12-16)

- Section 5 as built, in `Database::set_cluster` (every join: msqld's databases at the
  start, branches, CREATE DATABASE's; the embedded engine's `open_cluster` users): a
  database whose own catalog has roles (other than the predefined, or predefined ones with
  members stored) or attributes of its own (`Storage::own_roles`, `own_db_attrs`) has them
  taken in one statement that writes both stores (two phases, C3):
  - a role of a name the cluster has is the cluster's (its attributes kept; a difference
    is a line on stderr), the cluster superuser's name the bootstrap superuser (RID 0),
    any other made in the cluster with its attributes and password verifier; then the
    members, by the cluster's RIDs, those not there already (a role's own membership in
    itself dropped);
  - every owner, ACL item (grantee and grantor; two that become one grantee and grantor
    merged), default privilege (its role and items), policy role (the bootstrap
    superuser dropped from one: PostgreSQL's policies name no superuser) and the database's
    attributes (owner, ACL, ALTER ROLE IN DATABASE SET's keys; the cluster's own kept when
    it has some) rewritten;
  - the own roles', `predefrole` and attributes' objects removed (`forget_own_roles`):
    joined again, nothing is taken; opened alone after, the file has no role but the
    bootstrap superuser.
  A directory's databases are joined in the directory's order, so a name in two of them
  has the first one's attributes (section 5). A line on stderr says how many roles were
  taken.
- H-R15: a membership that would close a loop with the cluster's (two files each loop-free
  alone) is not taken (a line on stderr), AddRoleMems' check. A database joined to an
  embedded cluster (no server) with the OID of another store's joined database gets a
  new one (files made alone all have OID 5, and the cluster keeps the databases'
  attributes by OID: they shared one owner, ACL and ALLOW_CONNECTIONS). A server numbers
  its databases itself (msqld's L3).
- PostgreSQL's regression files: roleattributes.sql (80 units) and
  privileges_predefined.sql (privileges.sql's parts on pg_read_all_data,
  pg_write_all_data, pg_signal_backend, pg_database_owner, pg_maintain; 101 units; CLUSTER
  and information_schema's role views left out) equal PostgreSQL 19's, no unit known to
  differ. The rest of privileges.sql needs what is not here (large objects, regrole, LOCK,
  information_schema.enabled_roles, the role-grant chains' CASCADE rules): 1072 of its 1487
  units equal.
- Found by the files and the laws' tests, fixed:
  - pg_has_role's `WITH ADMIN OPTION` was plain membership; it is an explicit grant's ADMIN
    (`'a'`), and a list of privileges is any of them (PostgreSQL's): the database's owner
    is pg_database_owner's member without ADMIN; a role is not its own admin.
  - VACUUM, ANALYZE, REINDEX had no MAINTAIN check: VACUUM and ANALYZE skip a relation
    without it (WARNING 'permission denied to vacuum "t", skipping it'), REINDEX TABLE /
    INDEX fail (42501 for the table / index), REINDEX SCHEMA needs the schema's owner or
    pg_maintain; REINDEX TABLE of a table without indexes: PostgreSQL's NOTICE.
  - A relation named through its schema needs the schema's USAGE (PostgreSQL's
    LookupExplicitNamespace: 42501 'permission denied for schema s' at the name, before the
    relation's own check and row security); a view's own names are its owner's, looked up
    at its creation, not checked again. A name found by the search path is not checked
    (PostgreSQL leaves a schema without USAGE out of the path; open).
- Laws' tests (tests/unit/sql_cluster_test.cpp [law]): L1, L2, L4 are CL3's, CL4's and
  CL6's tests; L3: 300 random role statements (CREATE / DROP ROLE, owners, grants, default
  privileges, policies, schemas, REASSIGN / DROP OWNED) over two databases of a cluster,
  after each no owner, ACL item, default privilege, policy role or datdba of either names
  a missing role. Its first run found that a cluster without a server (no
  `ServerHooks::role_references`) does not count the other databases' references at DROP
  ROLE: the count is the server's (CL4); the test installs the hook as msqld does, and an
  embedded user of `open_cluster` with several databases must too. L5: ten roles (none,
  nine predefined) against ten statements, each allowed exactly when PostgreSQL 17 allows
  it (checked against PostgreSQL 19 by pgdiff: 393 units equal).
- Costs: no new work without roles (the checks start after `has_roles()`); callgrind,
  build/release, `sql_bench 100000`: point 14 376 938 031 (CL7) -> 14 382 590 843,
  keyed-insert 15 108 567 520 -> 15 114 204 377 (+0.04%: `Ctx::zone()`'s code, eval.cpp
  compiled again, +36 instructions a statement, and memcmp +21; no new path). A login (trust, Python's client, build/dev, 1000 logins on loopback): 112.1-112.4 us with `--db FILE` (no cluster), 112.2-112.7 us with `--data DIR` (the cluster's roles, no pg_hba.conf): the cluster costs a login nothing measurable.
- Tests: [cl8] (a file's roles taken: owners, column and table ACLs, default privileges,
  policies, the database's owner and role settings, members, the cluster's attributes kept,
  nothing taken twice; MAINTAIN; pg_has_role's ADMIN; a schema's USAGE), [law] (L3, L5),
  tests/msqld/cluster_test.py (a directory made by `--db FILE` with a role started with
  `--data`: the role logs in with its password, owns its table, DROP ROLE from another
  database counts it), tests/pgdiff/inputs/roleattributes.sql, privileges_predefined.sql.
