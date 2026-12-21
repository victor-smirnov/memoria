# msqld: many databases in one server

Status: done, 2026-12-13 (DB1–DB6, section 2).

`msqld --db FILE` serves one database (docs/msql-design.md, M3). A server as PostgreSQL's,
MySQL's or SQL Server's serves many: a client names one at its connection (the startup's
`database`), `CREATE DATABASE` and `DROP DATABASE` make and remove them, `pg_database`
lists them. This document says how msqld does it.

## 1. Decisions

### D1. A data directory; a database is a file in it

`msqld --data DIR` serves the databases of `DIR`: each is a store file `DIR/NAME.mdb`
(the OLTP store for a new one; an existing file opened as the kind it is). The directory
is the list of databases: no cluster store, no cluster catalog.

- A name is a file name: characters other than `A-Z a-z 0-9 _ - .` (and a leading `.`) are
  written `%XX` (UTF-8 bytes), so any SQL identifier is a name; `NAME` is decoded when the
  directory is read. Files that are not `*.mdb` are ignored; a `*.mdb.new` (a
  `CREATE DATABASE` cut short by a crash) is removed at the start, with a note on stderr
  (A-R10).
- An empty (or new) directory gets the database `postgres` (PostgreSQL's `initdb` makes
  it; clients connect to it to create others).
- `--db FILE` stays: one database, the startup's `database` ignored, `CREATE DATABASE`
  refused (`0A000`, "msqld --db serves one database: CREATE DATABASE needs msqld --data
  DIR"). So does neither (a database in memory). The embedded engine (`sql::Database`
  without a server) refuses them the same way.

Why files, not one store with a branch per database: a database is then what the embedded
engine, `msql FILE`, datascope and backups already know; its writer, its group commit and
its caches are its own (D4); `DROP DATABASE` frees its space at once.

### D2. A database's identity is in its own snapshot

The state-in-snapshot rule: every database keeps what identifies it in its own store.

- Its name is its file's name (D1): the directory is the snapshot of the list.
- Its OID (pg_database.oid, pg_stat_activity.datid) is its database object's (RID 1;
  PostgreSQL's postgres has 5, as the bootstrap gives). `CREATE DATABASE` writes the new
  store's: the largest OID of the server's databases plus one, from 16384
  (FirstNormalObjectId). A server that finds two databases of one OID at its start (files
  copied in) gives the later name a new one, written to its store, and says so on stderr.
- Encoding, locale: fixed (UTF8, "C"); roles are the cluster's, in
  `DIR/global/catalog.mdb` (docs/msqld-cluster-design.md, CL4); a database's owner, ACL,
  limits and settings too (CL5: its creator owns it).

### D3. The statements

| Statement | Does |
|---|---|
| `CREATE DATABASE name [[WITH] option [=] value ...]` | a new store `DIR/name.mdb`, empty, or a copy of `TEMPLATE`'s |
| `DROP DATABASE [IF EXISTS] name [[WITH] (FORCE)]` | its sessions refused or ended (FORCE), its store closed, its file removed |
| `ALTER DATABASE name RENAME TO new` | its file renamed (no session connected to it) |

PostgreSQL's errors, by their SQLSTATEs:

- `25001` "CREATE DATABASE cannot run inside a transaction block" (DROP, ALTER the same);
- `42P04` database "x" already exists; `3D000` database "x" does not exist (IF EXISTS:
  a notice, "database \"x\" does not exist, skipping");
- `55006` "cannot drop the currently open database"; "database \"x\" is being accessed by
  other users" with detail "There is 1 other session using the database." (or "There are
  N other sessions ..."); RENAME: "current database cannot be renamed";
- `55006` "source database \"x\" is being accessed by other users" (TEMPLATE);
- before an "is being accessed" refusal the other sessions are given 5 s to end
  (PostgreSQL's CountOtherDBBackends: 50 times 100 ms; A-R5);
- options: `TEMPLATE`, `OWNER`, `ENCODING` ('UTF8' only: else `22023`), `LC_COLLATE`,
  `LC_CTYPE`, `LOCALE` ('C' or 'POSIX'), `LOCALE_PROVIDER` (libc), `IS_TEMPLATE`,
  `ALLOW_CONNECTIONS`, `CONNECTION LIMIT`, `TABLESPACE` (pg_default), `STRATEGY`: taken
  and checked as stated; `OWNER`, `IS_TEMPLATE`, `ALLOW_CONNECTIONS`, `CONNECTION LIMIT`
  are the database's attributes (docs/msqld-cluster-design.md, CL5; were refused with
  `0A000`).
  An unknown option: `42601` option "x" not recognized.
- `TEMPLATE template0` or `template1` (and none): an empty database. Another database: a
  copy of its last commit (the store's copy_to); no session of it may be connected (above).

The engine parses them (SK::create_database, drop_database, alter_database) and calls the
server (ServerHooks: `create_database`, `drop_database`, `rename_database`, `databases`);
without a server they fail as D1 says.

### D4. The server: one Server, a Hosted per database

`Server` keeps what is the process's: threads and their domains, the balancer and
admission (P5), the sessions' process IDs (cancel, pg_terminate_backend), the listener.
A `Hosted` keeps what is a database's: its `sql::Database` core, its home thread (its
writer's, P0), its transaction lock (the memory store's owner), its checkpoint clock, its
sessions.

- A database's home thread: the thread with the fewest homes when it is opened (the main
  thread first). Two databases' writes then run on two threads, their group commits apart.
- The databases are opened at the start (D2 needs their OIDs) and by CREATE; closed by
  DROP and at the stop.
- A session is placed on a thread before its startup (P5b), and gets its database at the
  startup: `database`, or the user's name when not given (PostgreSQL's). None of that name:
  FATAL `3D000` database "x" does not exist. Its reads run on its thread, its writes at its
  database's home (P3.2, unchanged); a memory store's database runs all at its home.
- Laws: (L1) a session reads and writes only its own database's store; (L2) a database
  dropped or renamed has no session; (L3) every database has a distinct OID; (L4) the
  databases a server serves are the directory's `*.mdb` files, at its start and after each
  CREATE, DROP, RENAME.

### D5. What is a database's and what is the server's

As PostgreSQL's: NOTIFY reaches the sessions of its database; pg_stat_activity shows every
session of the server, each with its datid and datname; pg_cancel_backend and
pg_terminate_backend reach any session; current_database() and information_schema's
catalog name are the session's; `msql_workers`, `msql_domains` the server's.

### D6. Costs

The connection's lookup of its database is once, at the startup: a statement costs what it
did (callgrind's point query on one database, before and after). Each open database keeps
its own caches (a thread's first level, its domain's second: per store); a server of many
databases bounds them with MEMORIA_SQL_READER_CACHE and MEMORIA_SQL_DOMAIN_CACHE (a shared
budget is open question 1). Writes of two databases run on two threads: measured by
pgbench's updates against two databases at once, against one.

## 2. Stages

All done 2026-12-13.

- **DB1.** This document.
- **DB2.** The engine: the grammar (`database_stmt`, KW_DATABASE a bare label: `database`
  is still a name) and lowering of CREATE, DROP, ALTER DATABASE (SK::create_database,
  drop_database, alter_database; DbOpt); the options checked (`database_statement`);
  ServerHooks `databases`, `create_database`, `drop_database`, `rename_database`;
  pg_database and pg_stat_activity from the server's list; `Database::set_name`,
  `database_oid`, `set_database_oid` (the database object's `datoid`); `copy_to`,
  `close_thread_reads_of`. Tested without a server and with hooks
  (tests/unit/sql_session_messages_test.cpp, "a server's databases").
- **DB3, DB4.** msqld: `Hosted`, `--data DIR`, the startup's `database`, a home per
  database, CREATE (TEMPLATE: copy_to), DROP (FORCE: pg_terminate_backend's, waited for),
  RENAME, OIDs given again to files copied in. Tested over the protocol
  (tests/msqld/msqld_test.py, `many_databases`, on one and four threads): connect, 3D000,
  isolation, pg_database, pg_stat_activity, NOTIFY's reach, a cancel across, DROP with
  sessions and FORCE, RENAME, TEMPLATE, a restart.
- **DB5.** msql: `\c DBNAME [USER [HOST [PORT]]]` keeps the rest of the connection
  (psql's; `-` the current one), quiet with `-q`, "Previous connection kept" on stderr;
  `\l` (tests/msqld/msql_remote_test.py).
- **DB6.** Costs, measured:
  - callgrind, `sql_bench 20000 point`, q_run: OLTP 40188 -> 40234 instructions (+0.1%);
    memory 44307 -> 45392, all of it glibc's `_int_malloc` (1645 -> 2731: the heap as the
    setup left it), the engine's own functions the same.
  - pgbench, release msqld on the 970 Pro's ext4, 8 threads, point SELECT `-M prepared`, 16
    clients, one database: 335k and 342k tps before, 344k and 315k after (noise).
  - pgbench, UPDATE by key (100k rows, autocommit, each commit durable): one database,
    32 clients 2520 tps, 64 clients 2652; two databases at once, 16 + 16 clients 1636 +
    1518 = 3154 (+25%), 32 + 32 clients 2037 + 2060 = 4097 (+55% over 64 on one): each its
    writer, its home thread and its group commit.

## 3. Open questions

1. One cache budget for all databases (the domain caches are per store).
2. Per-database settings (`ALTER DATABASE SET`, `CONNECTION LIMIT`, `ALLOW_CONNECTIONS`):
   closed by docs/msqld-cluster-design.md, CL5 (2026-12-16): the cluster's system
   database's, the database's own catalog's without a cluster.
3. Databases opened lazily (a server of thousands): needs OIDs without opening.
