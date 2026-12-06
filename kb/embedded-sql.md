```writ
{
  id: "embedded-sql",
  title: "SQL inside a process, with PostgreSQL's dialect and wire protocol",
  status: "works",
  reviewed: "2026-12-06",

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
      because: "the database is a memory store, read whole at open; hash joins, groups and sorts keep their state in memory, with no spill to disk" },
    { if: "several transactions must write at the same time",
      instead: "PostgreSQL",
      because: "the engine runs one transaction at a time (msqld's connections take turns, as SQLite's)" },
    { if: "the queries are analytics over large tables",
      instead: "DuckDB",
      because: "the engine is a single-threaded row interpreter (with a JIT for filters and projections), built for OLTP and CEP; there is no columnar executor and no cost-based join order" },
    { if: "an application needs PostgreSQL's full dialect",
      instead: "PostgreSQL",
      because: "the engine implements a subset: no foreign keys, no triggers or procedural languages, no COPY, one-dimensional arrays, no GROUPING SETS, no dollar-quoted or E'' strings" },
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
    "sql.database.api": "c23676407febb9a6",
    "sql.database.statement": "eb813280824fbf42",
    "sql.storage.end_statement": "635418cd3995850d",
    "sql.storage.savepoint": "27f039bc0eaa0949",
    "sql.capi.header": "1e1cca588e7fbd48",
    "docs.msql.transaction_lock": "65c76f763a1b956e"
  },
  stamped_at: "237304d9f",
  docs: ["docs/sql-engine-design.md", "docs/sql-tables-design.md", "docs/msql-design.md", "docs/sql-capi-design.md", "docs/sql-pg-compat-design.md"],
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
```

Errors are `Expected`s; `sqlstate(e)`, `sql_message(e)` and `sql_detail(e)` read
PostgreSQL's code, message and DETAIL (a duplicate key's "Key (id)=(1) already exists.").
SQL's `PREPARE` / `EXECUTE` / `DEALLOCATE` work too: the session's prepared statements by
name, beside the `Statement`s a program holds.

**Other languages and processes.** One API across them, embedded or remote by the target:

- C: `memoria/sql/capi.h`, `libmsql.so` (SQLite's shape, PostgreSQL's type OIDs, SQLSTATEs and
  DETAIL; the packages give the DETAIL as their stock drivers do).
- Python: `memoria_sql`, DB-API as psycopg's; `connect(":memory:" | path | "postgresql://...")`.
- Node: `memoria-sql`, a synchronous `Database` as better-sqlite3's and `connect()` as
  node-postgres's.
- Java: `org.memoria.sql.MemoriaSql.connect("jdbc:memoria:path" | "jdbc:postgresql://...")`.
- `msqld --db FILE` serves one database over PostgreSQL's protocol (SCRAM, TLS): `psql`,
  pgjdbc, psycopg, asyncpg and node-postgres connect to it unchanged. `msql` is the
  interactive shell, for a file or a server.

Their tests (`tests/bindings`, `tests/drivers`) run the same program embedded, against
msqld, and against PostgreSQL, and compare the outputs.

**Transactions.** A statement outside `BEGIN` commits on its own. A transaction writes a
branch of the store; `COMMIT` makes it the master, `ROLLBACK` drops it. `SAVEPOINT` commits
the branch and branches it again, so `ROLLBACK TO` undoes everything after it, DDL
included, without an undo log; the cost is a copy of each tree path written after a
savepoint. A failed statement aborts the transaction (`25P02` until `ROLLBACK` or
`ROLLBACK TO`), as in PostgreSQL.

**Durability.** A commit changes the store in memory. `Database::open(path)` reads the file
whole; `checkpoint()` (or `CHECKPOINT`) and closing write it. msqld checkpoints every
`--checkpoint-interval` seconds (60) and when it stops. A process that dies loses what was
committed after the last write.

**Beyond SQL.** `Database::attach(name, relation)` reads a relation of the table model
(any Memoria container with an adapter) as a read-only table; datascope's SQL runs this way
(kb/store-introspection.md). `sql::DatalogEngine` runs Datalog in Soufflé's syntax over the
same executor, incrementally when asked (docs/sql-engine-design.md, sections 5 and 8).

## Not measured

There is no comparison with SQLite or PostgreSQL on the same queries yet. The engine's own
costs (instructions per row of scans, point reads, inserts) are in docs/sql-engine-design.md
and docs/sql-tables-design.md, from `benchmarks/sql_bench`.
