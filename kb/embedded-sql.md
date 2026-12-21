```writ
{
  id: "embedded-sql",
  title: "SQL inside a process, with PostgreSQL's dialect and wire protocol",
  status: "works",
  reviewed: "2026-12-20",

  problem: "Query and change tables with SQL from inside a program, as with SQLite, in PostgreSQL's dialect, and reach the same database from other processes with PostgreSQL's drivers.",
  forces: ["SQL in the process, no server to run", "PostgreSQL's dialect, types and errors", "the same program embedded and against a server", "Memoria containers read as tables", "Datalog and incremental queries over the same engine"],

  use_when: [
    "a program needs SQL tables in its own process, and the database fits in memory",
    "the SQL is PostgreSQL's (its types, SQLSTATEs, catalog), and the program may later talk to a PostgreSQL server through the same driver",
    "Memoria containers, or other relations of the table model, are to be queried as tables (Database::attach)",
    "recursive or incremental queries (Datalog, CEP) are wanted next to SQL over one engine"
  ],
  avoid_when: [
    { if: "each commit must survive a crash of the process",
      instead: "SQLite (WAL mode) or PostgreSQL",
      because: "the database file is written at CHECKPOINT and when the database closes (msqld: every 60 s by default), not at each commit; a crash loses the commits since" },
    { if: "the data do not fit in memory",
      instead: "SQLite or PostgreSQL; DuckDB for analytics",
      because: "the database is a memory store, read whole at open (sorts, hash aggregates and hash joins past work_mem spill to the session's files, but the tables stay in memory)" },
    { if: "several transactions must write at the same time",
      instead: "PostgreSQL",
      because: "the engine runs one writing transaction at a time (msqld's writers take turns, as SQLite's in WAL mode; readers do not wait)" },
    { if: "the queries are analytics over large tables",
      instead: "DuckDB",
      because: "the engine is a single-threaded row interpreter (with a JIT for filters and projections), built for OLTP and CEP; there is no columnar executor and no cost-based join order" },
    { if: "an application needs PostgreSQL's full dialect",
      instead: "PostgreSQL",
      because: "the engine implements a subset (foreign keys, triggers, SQL and PL/pgSQL functions, pg_trgm and full text search are there; XML, rules, loadable extensions and table partitions are not), COPY to or from the server's files only with Database::allow_server_files (COPY FROM and TO STDIN/STDOUT in text, CSV and binary are there), one-dimensional arrays (regular expressions, regexp_* and SIMILAR TO are PostgreSQL's own engine, ported)" },
    { if: "a production system needs it today",
      instead: "SQLite or PostgreSQL",
      because: "the engine is new (December 2026); its file format is the memory store's image and may change" }
  ],
  alternatives: [
    { name: "SQLite", try_first_if: "embedded SQL with durable commits is the need",
      fails_when: "PostgreSQL's dialect and drivers are required, or Memoria containers and Datalog are to be queried in place" },
    { name: "PostgreSQL", try_first_if: "concurrent writers, durability, or the full dialect are needed",
      fails_when: "a server process and its administration are not wanted inside an application" },
    { name: "DuckDB", try_first_if: "the queries are analytical scans and aggregates over large data",
      fails_when: "the load is many small transactions or point reads" }
  ],

  anchors: {
    "sql.database.api": "f252607d4d770b2a",
    "sql.database.statement": "5544eedfd4eca57b",
    "sql.storage.end_statement": "7558f79aad74b440",
    "sql.storage.savepoint": "76dc42dad4e0f901",
    "sql.capi.header": "3ad269fd241f5fc1",
    "docs.msql.transaction_lock": "db6db0127c876bc4"
  },
  stamped_at: "51d37406d",
  docs: ["docs/sql-engine-design.md", "docs/sql-tables-design.md", "docs/msql-design.md", "docs/sql-capi-design.md", "docs/sql-pg-compat-design.md", "docs/session-store-design.md"],
  examples: ["kb/examples/embedded-sql/orders.cpp"],
  related: ["versioned-kv", "store-introspection"]
}
```

# SQL inside a process

Memoria's SQL engine (`dsl-engine/sql`) is a database in the manner of SQLite: a library
in the process, a file or memory, prepared statements stepped row by row. Its dialect,
types, error codes and catalog are PostgreSQL's, so a program can move between the embedded
engine and a server by its connection string. Its tables are Memoria containers: heaps and
indexes are B+trees of the memory copy-on-write store, and a transaction is a branch of it.
A file can instead be an OLTP store (`Database::open(path, StoreKind::oltp)`; an existing
file opens as the kind it is): each commit is durable, the file is the store; its savepoints
are an undo log of the rows written after them (`ROLLBACK TO` writes each row back, about
1.3 times its write; DDL after a savepoint makes its `ROLLBACK TO` `0A000`). `StoreKind::swmr` is
the same with block counters inside: the transactions, savepoints and threads of an OLTP store,
and the database is the branch `main` of a store of branches: `Database::branch(name)` opens
another branch's database (its own catalog and sessions; one writer for the store),
`memoria_branch(name)` makes one at the current branch's head, `memoria_branch_delete` removes
one with no sessions, the view `memoria_branches` lists them. Each commit is a point of the
history, kept 7 days (`Database::set_history_retention`; about 52 KB and 2 ms more a durable
commit than with none, 0): `memoria_log` and `memoria_points` list them, `Database::at(point or
time)` reads one, read only (docs/sql-branches-design.md). A session's temporary tables are in a store of its own,
a file in TMPDIR (msqld's `--temp-dir`) removed when the session ends; they are never in the
database's file, and `ROLLBACK TO` a savepoint made before a temporary table was written is
`0A000` (docs/session-store-design.md). What sorts, hash aggregates, DISTINCT, set
operations, windows and hash joins spill past `work_mem` goes to the session's results store
of the thread the statement runs on (a file in the same directory; a server runs a session
on several threads, and a store is used on its own thread only, SS7): a `Vector<UBigInt>`
an operator's partition or run, removed with it (`Database::spills_alive()` is 0 between
statements).

## How

The example `kb/examples/embedded-sql/orders.cpp` runs as a test. It opens a database in a
file, creates a table and an index, inserts rows through a prepared statement with
parameters, rolls back to a savepoint, reads a duplicate key's SQLSTATE (`23505`), groups
with an aggregate and a window, looks rows up by the index, checkpoints, and reads the file
again:

```cpp
auto db = *Database::open("orders.msql");              // Database::open(): in memory
db.exec("CREATE TABLE orders(id integer PRIMARY KEY, ...)");
auto insert = *db.prepare("INSERT INTO orders VALUES ($1, $2, $3, $4)");
insert.bind(1, Value::of_int(TypeId::int4, 1));         // cast to the column's type
while (*st.step()) { format(st.column(0)); }            // a row at a time
db.checkpoint();                                        // the file is written here
db.close();                                             // and at the end: its error, if any
```

Errors are `Expected`s; `sqlstate(e)`, `sql_message(e)` and `sql_detail(e)` read
PostgreSQL's code, message and DETAIL (a duplicate key's "Key (id)=(1) already exists.").
SQL's `PREPARE` / `EXECUTE` / `DEALLOCATE` work too: the session's prepared statements by
name, beside the `Statement`s a program holds. A parameter left unbound reads NULL; `exec`
(no values come with it) refuses a statement reading `$n` with `42P02`, and a program
running text it did not write the same way calls `Statement::require_no_params()`.
`step()` takes a query's rows from a fiber of the session's thread that makes them a batch
(256 rows) at a time, so memory is a batch's whatever the result's size
(docs/session-store-design.md 7.3.3). Another statement of the session drains a query read
in part first (SS-L8): its remaining rows are kept (past work_mem in a table of the session's
results store, a file in the temporary directory), so a loop that runs a statement per row
of another holds the outer result there. A SCROLL cursor's rows given go the same way. `Statement::stream(sink)`
gives the rows as the plan makes them, keeps none and costs about 1150 fewer instructions a
row. A sink that blocks holds a `Statement::Suspension`, and msqld
streams this way (docs/sql-streaming-results.md).
A `Statement` is re-planned after DDL to the table's new columns; a named `PREPARE`'s, or
one after `Statement::fix_result_shape()` (a server whose client holds the columns'
description), fails with `0A000` when its result's types change.
`COPY ... TO STDOUT` writes to the callback a program gives with `Statement::copy_streams`
(text, CSV, json or binary, as PostgreSQL's; a chunk a row); `COPY ... FROM STDIN` pulls the data's chunks from
its `in` callback (a chunk may end anywhere in a line; an empty optional ends the data;
`copy_direction()` says which a statement needs); without one either fails with `0A000`.
COPY FROM keeps its rows until the statement ends, as INSERT ... SELECT does. `COPY ... 'file'`
needs `Database::allow_server_files(true)`, else it is PostgreSQL's `42501`
(docs/sql-copy-design.md). The C API's `msql_copy_streams` takes two C callbacks; the
packages wrap them as their drivers do: Python's `cursor.copy()` (psycopg's) and
`copy_expert`, Node's `db.copyFrom` / `db.copyTo`, Java's `CopyManager` (pgjdbc's).

**Other languages and processes.** One API across them, embedded or remote by the target:

- C: `memoria/sql/capi.h`, `libmsql.so` (SQLite's shape, PostgreSQL's type OIDs, SQLSTATEs and
  DETAIL; `msql_errfield` an error's other fields by libpq's letters: HINT, CONTEXT, the schema,
  table, column, constraint and type it is about; the packages give the DETAIL as their stock
  drivers do).
- Python: `memoria_sql`, DB-API as psycopg's; `connect(":memory:" | path | "postgresql://...")`.
- Node: `memoria-sql`, a synchronous `Database` as better-sqlite3's and `connect()` as
  node-postgres's.
- Java: `org.memoria.sql.MemoriaSql.connect("jdbc:memoria:path" | "jdbc:postgresql://...")`.
- `msqld --db FILE` serves one database over PostgreSQL's protocol (SCRAM, TLS): `psql`,
  pgjdbc, psycopg, asyncpg and node-postgres connect to it unchanged. `msqld --data DIR`
  serves a directory's databases (`NAME.mdb` each; `postgres` made in a new one): a client
  names one at its connection, `CREATE DATABASE [TEMPLATE x]`, `DROP DATABASE [WITH
  (FORCE)]`, `ALTER DATABASE ... RENAME TO` make, remove and rename them; each has its own
  writer thread, so writes to two databases do not wait for each other
  (docs/msqld-databases-design.md). Their OLTP stores' caches share one bound,
  `--cache-budget MiB`, divided by their reads from the device (`msql_caches`;
  docs/msqld-cache-budget-design.md). An embedded `Database` refuses those statements
  (`0A000`); a server gives its databases' names, OIDs and hooks
  (`Database::set_name`, `set_database_oid`, `ServerHooks::databases`). `msql` is the
  interactive shell, for a file or a server (`\c DBNAME`, `\l`).
- Backups and moves: PostgreSQL's `pg_dump` (17 or later; plain, `-Fc` with
  `pg_restore`) and `pg_dumpall` dump a msqld database. The dump restores into another msqld
  database, or into PostgreSQL (docs/sql-pg-dump-design.md). Expressions keep their own
  spelling in it, not ruleutils'.
- A database's locale (`Database::locale`, `set_locale`): an embedded one is `C`
  (ASCII's `lower`, `ILIKE`, regex classes, pg_trgm's words), msqld's new ones
  `C.UTF-8` (`--locale`; Unicode's, so Russian text works); the order is the same.
  Use `C.UTF-8` for text in other languages than English
  (docs/sql-fts-extensions-design.md, L1).

Their tests (`tests/bindings`, `tests/drivers`) run the same program embedded, against
msqld, and against PostgreSQL, and compare the outputs.

**Transactions.** A statement outside `BEGIN` commits on its own. A statement that only reads
reads the committed snapshot; a transaction writes a branch of the store, begun at its
first write; `COMMIT` makes it the master, `ROLLBACK` drops it. `SAVEPOINT` commits
the branch and branches it again, so `ROLLBACK TO` undoes everything after it, DDL
included, without an undo log; the cost is a copy of each tree path written after a
savepoint (that is the memory store's; an OLTP store's is the undo log above). PL/pgSQL's
`EXCEPTION` blocks are savepoints of the same kind (docs/sql-functions-design.md, F4). A
failed statement aborts the transaction (`25P02` until `ROLLBACK` or
`ROLLBACK TO`), as in PostgreSQL; a caller that parses statements itself reports its
errors with `Database::fail_transaction()`. `SET` is undone by `ROLLBACK` and `ROLLBACK TO`.
`Database::session()` opens another session of the same database, used from the same
thread: its own transactions, settings, temporary schema, prepared statements and cursors.
In an OLTP store a session may also be used on another thread (docs/msqld-parallelism-design.md,
P3.2): there it reads the last durable commit through the thread's read context, with the
catalog that goes with it, and a write fails with `0A000`; `portable()` says its next
statement may run on either thread (no transaction, no temporary schema). Such a thread
calls `Database::release_thread_reads()` when idle and `close_thread_reads()` before its end.
A session's snapshot kept between statements is its thread's: before a statement of the
session runs on another thread, and after, `release_view()` lets it go on the thread that
read it (one let go elsewhere aborts with a message).
A session's work is its fiber's: a program that runs its calls in fibers of their own
calls `Database::adopt()` (or `Statement::adopt()`) first, as the C API and msql's local
mode do: they run a database on a home reactor of `sql::embedded`, a call per fiber, the
caller's thread waiting (docs/session-store-design.md 7.3.8); the C API's `step` takes 256
rows a call.
It sees the others' commits at its next statement outside a transaction; a transaction
block that only read commits nothing. One writer at a time: a transaction that writes holds
the database from its first write to its end (or to its error, with no savepoint: its
writes are rolled back then, as PostgreSQL's locks are released), another session's write
waits (`lock_timeout`: `55P03`; a cycle with advisory locks: `40P01` after
`deadlock_timeout`) or, from the same thread, fails with `40P01`; it writes on the others' commits,
`40001` when their DDL changed the catalog it read. Readers do not wait.
msqld gives each connection such a session. Temporary tables (`CREATE TEMP TABLE`,
`ON COMMIT`, `DISCARD TEMP`) are the session's: a server drops a connection's when it
ends; an embedded database drops them at `close()`, and its file's next open drops any a
dead process left (docs/sql-temp-tables-design.md). `LISTEN` / `NOTIFY` work between the sessions of one
`Database` (a server's connections): an embedded program reads its own with
`Database::take_notifications()`, a server gives each session `set_session(pid, wake)`
(docs/sql-notify-design.md); sessions of other processes are not notified. A server sets
a connection's startup parameters with `set_startup`, so `RESET` returns to them, and keeps
`pg_stat_activity` with `Settings::set_client_query` and `set_waiting`. A session's SET LOCAL
bookkeeping travels in its `Settings`; a server running settings-only statements beside
another session's transaction opens their implicit block with `set_implicit_block` and ends it
with `end_implicit_block` (PostgreSQL's: SET LOCAL lasts to the Query's or the batch's end). Its ParameterStatus
values come from `reported()` or, for an idle session's own `Settings`, `each_reported`. A statement nesting past 2 MB of stack (or 200 levels of parentheses) is `54001`.

**Stopping a statement.** `Database::interrupt()` is shared with any thread. Its
`request()` fails the running statement, or the next one when none runs, with `57014`, like
any failed statement. `set_budget(ms)`, or `SET statement_timeout`, bounds each statement.
The executor polls every 1024 rows, at about 6 instructions per scanned row
(docs/sql-interrupt.md). A statement interrupted before it writes does not start writing
(`57014` when it would take the writer). msqld takes PostgreSQL's CancelRequest,
`pg_cancel_backend(pid)` and `pg_terminate_backend(pid[, timeout])` (a session ended with
the FATAL `57P01`); `pg_sleep` waits without holding its thread. An embedded database's
sessions all have the process's pid, so there these name the calling session itself.

**Sequences.** `CREATE SEQUENCE`, `nextval`, `currval`, `lastval` and `setval` have
PostgreSQL's syntax and messages (docs/sql-sequences-design.md), but the state is the
snapshot's, as all of a database's state: a sequence's value is a row its transaction
commits or rolls back. **Unlike PostgreSQL**, a rollback (or a failed statement) gives the
values back, so committed values have no gaps; and `nextval`/`setval` write: they take the
writer, so transactions taking values of one sequence run one after another, and msqld
runs such a `SELECT` on the database's thread (a view that calls nextval, read by a
session of another thread, fails with 0A000). A value of a committed transaction is as
durable as the commit. serial columns, OWNED BY, TRUNCATE ... RESTART IDENTITY and
pg_get_serial_sequence are PostgreSQL's (SQ2), as identity columns are (`GENERATED ALWAYS |
BY DEFAULT AS IDENTITY`, `OVERRIDING SYSTEM | USER VALUE`, ALTER COLUMN's identity forms;
SQ3): an identity column's sequence is an owned sequence object, its kind the table's SQL;
an identity or serial insert costs one constant nextval a row.
When a gapless, transactional counter is the point (invoice numbers), this is the tool;
when PostgreSQL's never-repeat-after-rollback is relied on, it is not.

**Durability.** In an OLTP store (`StoreKind::oltp`; msqld's default for a new file) each
commit is durable when it returns: a process killed loses none; `CHECKPOINT` makes a
consistency point. Commits of sessions in fibers of one thread (msqld's) are grouped: one
consistency point for the commits made while it was due (a commit of rows waits up to
2 ms for the others; DDL is durable at once), and the others see a commit once it is
durable. A COMMIT never waits for another session's open transaction (the store's
`flush_head()` makes the point under an open writer). `Database::set_no_sync()` (msqld
`--no-sync`) is PostgreSQL's `fsync = off`, for measurements: no device flushes, a commit
of rows published in memory without the group's wait, not durable. The thread's statements run one at a time; they let each other run where one
waits (for the writer, for durability, for a COPY's client). `msqld --threads N` spreads
the connections over N threads: reads of a session with no transaction run on its own
thread, everything else on the database's (16 clients of point SELECTs: 60k per second on
one thread, 316k on eight). `--domains numa|l3|CORES@NODE;...` binds the threads to
domains of cores, each domain sharing one cache of the read contexts; the server's sessions
see them in `msql_domains` and change them with `SELECT msql_set_domains('...')`
(`Database::set_server_hooks`; without a server it is `0A000`). New connections go to the
least loaded thread (`msql_workers`: sessions, busy fraction); `--max-active N` caps the
statements a thread runs at once; `--rebalance true` runs a busy thread's reads elsewhere
(off: a hop a message cost more than it saved); `msql_backend_thread()` names the thread. In a memory store a commit changes the store in memory. `Database::open(path)` reads the file
whole; `checkpoint()` (or `CHECKPOINT`) and closing write it (a new file, fsynced, then
renamed); `CHECKPOINT` in a transaction block writes when the transaction ends. msqld (a memory store's file: `--store memory`) checkpoints every
`--checkpoint-interval` seconds (60) when there were changes and no transaction holds the
database (a session idle in a transaction defers it), and when it stops. A process that dies
loses what was committed after the last write; a save it cut short leaves its temporary file,
removed at the next open.

**Beyond SQL.** `Database::attach(name, relation)` reads a relation of the table model
(any Memoria container with an adapter) as a read-only table; datascope's SQL runs this way
(kb/store-introspection.md). `sql::DatalogEngine` runs Datalog in Soufflé's syntax over the
same executor, incrementally when asked (docs/sql-engine-design.md, sections 5 and 8):
components, records, ADTs, `eqrel` and `choice-domain` included; 146 of Soufflé's 149
evaluation tests pass, and random programs give Soufflé's results (`tests/datalog/dldiff.py`),
sums of floats exactly rounded where Soufflé's last bit follows its rows' order. User functors
(`.functor`, C++ loaded at run time) are not supported.

## Not measured

There is no comparison with SQLite or PostgreSQL on the same queries yet. The engine's own
costs (instructions per row of scans, point reads, inserts) are in docs/sql-engine-design.md
and docs/sql-tables-design.md, from `benchmarks/sql_bench`.
