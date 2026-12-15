# The engine in other languages: the C API and the packages

Status: accepted 2026-12-06 (decided under the standing instruction to choose by
recommendation; docs/msql-design.md, M7's second part, stage M-f). Stages F-a..F-d below.

The SQL engine is a C++ library (`sql::Database`, `sql::Statement`). Java, Python and
JavaScript reach a server through their stock PostgreSQL drivers (M-e). In-process use,
SQLite's model and what the engine is for, needs a C ABI and a package per language over
it. A package is thin: the embedded engine through the C API, and for a server the stock
driver unchanged, behind one entry point, so that a program moves between the two by its
connection string.

## F1. The C API (`memoria/sql/capi.h`, `libmsql.so`)

SQLite's shape, PostgreSQL's values. Prefix `msql_`, opaque handles, `int` result codes:

```c
typedef struct msql_db msql_db;
typedef struct msql_stmt msql_stmt;

enum { MSQL_OK = 0, MSQL_ERROR = 1, MSQL_MISUSE = 21, MSQL_RANGE = 25, MSQL_ROW = 100, MSQL_DONE = 101 };

int  msql_open(const char* path, msql_db** db);      // NULL or "": in memory; a file: read or made
int  msql_close(msql_db* db);                        // checkpoint of a file database, then release
int  msql_exec(msql_db* db, const char* sql);        // every statement, results dropped
int  msql_prepare(msql_db* db, const char* sql, size_t len, msql_stmt** st, const char** tail);
// Its parameters' types as PostgreSQL OIDs, $1 first (a protocol's Parse); 0: inferred.
int  msql_prepare_typed(msql_db* db, const char* sql, size_t len, int ntypes, const uint32_t* types,
                        msql_stmt** st, const char** tail);
int  msql_checkpoint(msql_db* db);
char msql_transaction_status(const msql_db* db);     // 'I', 'T', 'E'

int  msql_bind_null(msql_stmt*, int i);              // 1-based, $1.. or ?
int  msql_bind_int64(msql_stmt*, int i, int64_t v);
int  msql_bind_double(msql_stmt*, int i, double v);
int  msql_bind_bool(msql_stmt*, int i, int v);
int  msql_bind_text(msql_stmt*, int i, const char* s, size_t len);   // the parameter's type's input
int  msql_bind_blob(msql_stmt*, int i, const void* p, size_t len);   // bytea
int  msql_clear_bindings(msql_stmt*);
int  msql_param_count(const msql_stmt*);
uint32_t msql_param_type(const msql_stmt*, int i);  // PostgreSQL's type OID

int  msql_step(msql_stmt*);                          // MSQL_ROW, MSQL_DONE, MSQL_ERROR
int  msql_reset(msql_stmt*);                         // the bindings stay
int  msql_finalize(msql_stmt*);

int         msql_column_count(const msql_stmt*);
const char* msql_column_name(const msql_stmt*, int i);    // 0-based
uint32_t    msql_column_type(const msql_stmt*, int i);    // PostgreSQL's type OID
int         msql_column_null(const msql_stmt*, int i);
const char* msql_column_text(msql_stmt*, int i, size_t* len);   // PostgreSQL's text form
const void* msql_column_blob(msql_stmt*, int i, size_t* len);   // bytea's bytes; others: the text
int64_t     msql_column_int64(const msql_stmt*, int i);   // integers, oid, bool; others 0
double      msql_column_double(const msql_stmt*, int i);  // floats, integers, numeric
int         msql_column_bool(const msql_stmt*, int i);

int64_t     msql_changes(const msql_stmt*);           // a DML statement's rows
const char* msql_tag(const msql_stmt*);               // "SELECT 3", "INSERT 0 1", ...
int         msql_notice_count(const msql_stmt*);
const char* msql_notice(const msql_stmt*, int i, char field);   // 'S' 'C' 'M' 'D' 'W'

// COPY ... FROM STDIN | TO STDOUT (docs/sql-copy-design.md, C4): its direction (0, 1
// in, 2 out) and format; its source and sink, set before the first step and called
// in it. in: a chunk in *data, *len, MSQL_ROW, or MSQL_DONE; out: a chunk (a row),
// MSQL_OK; MSQL_ERROR with *error ends the COPY with 57014. Inside them the
// connection's exec, prepare, step, reset, checkpoint and the running statement's
// copy_streams are MSQL_ERROR, 55000 "another command is already in progress"
// (Q-R21; copy_streams Q-R29: it replaced the callback running, a crash).
// finalize and close there are MSQL_MISUSE with the same 55000 on the handle, which
// stays (Q-R29: a binding told a refused close from a released handle whose write
// failed by nothing, and dropped the handle, or freed the callback's state).
int msql_copy_direction(const msql_stmt*);
int msql_copy_binary(const msql_stmt*);
int msql_copy_streams(msql_stmt*, msql_copy_in_fn in, msql_copy_out_fn out, void* ctx);

const char* msql_errmsg(const msql_db*);      const char* msql_stmt_errmsg(const msql_stmt*);
const char* msql_sqlstate(const msql_db*);    const char* msql_stmt_sqlstate(const msql_stmt*);
int         msql_error_position(const msql_db*);   // 1-based, characters of the prepared text; 0: none
const char* msql_errdetail(const msql_db*);   const char* msql_stmt_errdetail(const msql_stmt*);   // DETAIL; "" none
const char* msql_version(void);
```

- **Values** are PostgreSQL's: a column's type is its OID (`pg_type`'s, the catalog's of
  P-d), its text is the type's output function's (what the protocol's text format and psql
  show), so a language converts a value as its stock driver converts the protocol's text,
  and the two paths agree. The typed getters are the fast path of the common types; a
  parameter bound as text goes through the parameter's type's input function (a protocol's
  text parameter), so a language binds whatever it can print.
- **Errors** are recoverable (`MSQL_ERROR`) and belong to the handle the call was on: a
  `prepare`'s to the database, a `step`'s or `bind`'s to the statement; each has its message,
  SQLSTATE and position. Misuse that C can make (a NULL handle, an index out of range) is
  `MSQL_MISUSE` / `MSQL_RANGE`, not a crash; misuse it cannot detect (a freed handle) is
  undefined, as SQLite's.
- **Lifetimes**: a statement keeps its database's engine alive (`sql::Statement` holds it):
  `msql_close` with statements not finalized releases the handle, and the file is written
  when the last statement goes too. Garbage-collected languages finalize in any order.
  A column's text and blob live until the statement's next `step`, `reset` or `finalize`.
- **Threads**: a database and its statements are used by one thread at a time (the
  engine's session is one); different databases are independent. The bindings keep it for
  their users (Q-R29, 2026-12-12): Python's connection takes an `RLock` around its native
  calls (the module lets go of the GIL in a step), Java's `Db` a monitor its statements
  share (JDBC's objects are used from threads); Node's objects are one isolate's. Both
  locks are reentrant, so a COPY stream's call on its own thread meets the engine's 55000,
  not a deadlock. Since SS6e (docs/session-store-design.md 7.3.7) a database runs on
  its home reactor: a transaction begun on one application thread may be continued on
  another. A process forked after the reactors started gets `MSQL_MISUSE`.
- **`msql_prepare`** takes the first statement of `sql` and sets `*tail` past it (SQLite's
  loop over a script); an empty rest gives `*st == NULL` and `MSQL_OK`. Positions of its
  errors are in `sql`.
- No exception crosses the API: the functions are `noexcept` (an exception is a
  programming error or out of memory: docs/error-model.md, termination).

Laws (tests/capi/sql_capi_test.cpp): for every type of the engine's catalog and a value of
it, `msql_column_text` of `SELECT $1::T` with the value bound by `msql_bind_text` of its
text is that text (input and output functions round-trip, as the engine's `format` and
`parse_value`); the typed getters agree with the text (`msql_column_int64` is the integer
the text reads); a script's statements by the `prepare`/`tail` loop give the tags
`msql_exec` would; a statement used after its database's `msql_close` works.

**Build**: `libmsql.so` holds the engine (MemoriaSql and what it links), so every library
of the build is compiled position-independent (`CMAKE_POSITION_INDEPENDENT_CODE`, with
`-fno-semantic-interposition` so that calls inside a library stay direct and inlinable).
Executables link the same objects; the cost on the read path is measured (sql_bench and
the containers' probes, before and after).

## F2. Python: `memoria_sql`

A DB-API 2.0 module (PEP 249) over a CPython extension (`memoria_sql._native`, C++ on
the C API):

- `memoria_sql.connect(target=None)`: `None`, `":memory:"` or a path: the embedded
  engine; `"postgresql://..."` or a libpq `"host=... dbname=..."` string: psycopg's
  `connect` (the stock driver, imported then).
- paramstyle `format` / `pyformat` (`%s`, `%(name)s`, `%%`), psycopg's: a query moves
  between the two unchanged. The placeholders become `$n` outside literals, quoted
  identifiers and comments.
- Types as psycopg's: integers `int`, floats `float`, numeric `Decimal`, bool, text `str`,
  bytea `bytes`, date, time, timestamp, timestamptz `datetime` (aware for timestamptz),
  interval `timedelta`, arrays `list` of their elements' values, NULL `None`; others
  `str`. Parameters: `None`, bool, int, float, `Decimal`, `str`, `bytes`, dates and times
  (their ISO text), lists (an array's text).
- A connection is in a transaction from its first statement until `commit()`/`rollback()`
  (DB-API's, psycopg's default); `autocommit = True` runs each statement alone.
  `cursor.description` (name, type_code = OID, ...), `rowcount`, `fetchone`/`fetchmany`/
  `fetchall`, iteration, `executemany`, context managers. Errors: the PEP's classes, chosen
  by SQLSTATE's class as psycopg's, with `.sqlstate`.

## F3. JavaScript (Node): `memoria-sql`

An N-API addon (`memoria_sql.node`, C++ on `node_api.h`'s C functions, no node-gyp) and
`index.js`:

- `new Database(path?)`: synchronous, better-sqlite3's shape: `exec(sql)`,
  `prepare(sql)` → `Statement` with `run(...params)` → `{changes, command}`,
  `all(...params)` → rows as objects, `get(...params)`, `iterate(...params)`, `columns()`;
  `close()`.
- `connect(target)`: a promise of a client with node-postgres's `query(text, params)` →
  `{rows, fields, rowCount, command}` and `end()`: a path or `":memory:"` over the
  embedded `Database`, `"postgresql://..."` a `pg.Client` (the stock driver), so a
  program's queries are the same against both.
- Values as node-postgres's defaults (pg-types): int2, int4, oid, float numbers; int8 and
  numeric strings; bool; text strings; date, timestamp, timestamptz `Date`; bytea `Buffer`;
  arrays arrays; others strings. Parameters as node-postgres prepares them (`null`,
  numbers, strings, booleans, `Date`, `Buffer`, arrays).

## F4. Java: `memoria-sql`

A JDBC driver for the embedded engine over the Foreign Function and Memory API (Java
22+; no JNI code): `jdbc:memoria:` (memory), `jdbc:memoria:/path/file.mdb`.

- `Driver` (registered by `META-INF/services/java.sql.Driver`), `Connection`,
  `Statement`, `PreparedStatement`, `ResultSet`, `ResultSetMetaData`: the subset programs
  use (statements, `?` parameters with the common setters, result sets forward-only with
  the common getters by index and label, update counts, auto-commit and transactions,
  warnings from notices, batches). The rest throws `SQLFeatureNotSupportedException`.
  The classes are proxies of the interfaces (`java.lang.reflect.Proxy`) over a small
  implementation each: the interfaces' hundreds of methods are not written out.
- Values as pgjdbc's: `getObject` gives pgjdbc's classes per OID; `getString` the text.
  `ResultSetMetaData.getColumnType` gives pgjdbc's `java.sql.Types` per OID.
- The server through pgjdbc unchanged (`jdbc:postgresql:`); `org.memoria.sql.MemoriaSql.
  connect(url)` takes either.
- `DatabaseMetaData` of the embedded engine: later (it is pgjdbc's over `pg_catalog`; the
  embedded driver would run the same queries: noted).

## F5. Stages

| stage | what | done when |
|---|---|---|
| F-a | PIC build, `capi.h`, `libmsql.so` | the laws' tests; the costs before and after PIC |
| F-b | Python | one DB-API test run embedded (memory and file) and remote (msqld through psycopg), the same results |
| F-c | Node | one test through `connect()` embedded and remote (msqld through pg), the same results; the synchronous API's tests |
| F-d | Java | one JDBC test through `jdbc:memoria:` and `jdbc:postgresql:` to msqld, the same results |

Tests: ctest label `bindings` (`bindings.python`, `bindings.node`, `bindings.java`), run by
tests/bindings/run.py as tests/drivers' (msqld started for the remote half; skipped
without the language's runtime or its stock driver from tests/drivers/setup.sh).
Packaging for PyPI, npm and Maven (wheels, prebuilt addons, a jar with the library) is
publishing, after: the build makes each package's directory ready to install from.

## As built (2026-12-06)

**F-a.** `dsl-engine/sql/capi/capi.cpp`, `capi.h`, the version script `msql.map`
(exports `msql_*` only). Decisions met on the way:

- `libmsql.so` links libstdc++ statically (`-static-libstdc++`, `--no-undefined`): GCC 16
  needs `GLIBCXX_3.4.36`, the system's libstdc++ has 3.4.35, and the JVM, Node and
  Python have loaded the system's before the library comes. The language modules link it
  the same way, with `--exclude-libs,ALL`. Writ stays a shared library (it needs 3.4.32).
- **TLS.** The CPU heaps' thread-locals (`tls_heap`, `tls_malloc_heap`, `tls_reporting`,
  `tls_batches`) were `initial-exec`; a library with initial-exec TLS is marked
  `STATIC_TLS` and a `dlopen` fails ("cannot allocate memory in static TLS block": glibc
  keeps a little static TLS for dlopen). They have the default model now: a program's
  link relaxes the accesses to local-exec as before, the library's are
  general-dynamic.
- `msql_prepare` splits the text lexically before it parses (a `;` outside '', "", E'',
  $tag$, -- and /* */, as psql), so an error in a later statement does not fail the first.
- `msql_bind_text` checks the text is UTF-8 without NUL (22021, PostgreSQL's message).
- `msql_prepare_typed` came with the Python package: psycopg declares a parameter's type
  from the Python value (`int` → int2/int4/int8/numeric by its size, `float` → float8,
  `str` → unknown, ...), and an untyped `$n AS n` must give the same column type embedded
  as through msqld. msqld passes Parse's types the same way now (`Database::prepare(sql,
  declared)`); before it ignored them, and `SELECT $1` with an int8 parameter failed
  ("a value of type bigint in a column of type unknown").
- With the types declared, a parameter of a known type assigned to a column was
  converted to the column's type without its modifier (`varchar` to `char` and not
  `char(3)`: no padding; pgjdbc's `setString` into a `char(3)` column read back `ab`).
  The binder converts it by assignment as any expression now; only an untyped parameter
  goes through the type's input (tests/capi, "declared parameter types").
- **The cost of PIC** (and of the default TLS model), callgrind in `build/release`,
  instructions, before and after:

  | probe | before | after | |
  |---|---:|---:|---:|
  | `sql_bench 20000 scan`, `q_run` | 26,646,290 | 26,653,909 | +0.03% |
  | `sql_bench 20000 group`, `q_run` | 42,358,567 | 43,108,706 | +1.77% |
  | `sql_bench 20000 sort`, `q_run` | 63,779,085 | 63,939,653 | +0.25% |
  | `sql_bench 20000 rows`, `q_run` | 39,332,763 | 39,704,931 | +0.95% |
  | `sql_bench 20000 point`, `q_run` | 49,294 | 49,695 | +0.81% |
  | `frames_bench 20000 1 2000`, the program | 4,193,579,735 | 4,200,966,579 | +0.18% |
  | `frames_write_bench 20000 1`, the program | 599,383,224 | 602,448,739 | +0.51% |

  The growth is spread over the functions of the evaluation (`eval`, `dense::decode`,
  `accumulate`, `same`, `compare`, `hash`: 2–7% each, a few instructions a call: the
  GOT's loads of globals); no function stands out. Accepted: one build for programs and
  the library. A build without PIC for programs alone is an option of the presets if
  it is ever worth its second set of objects.
- `libmsql.so` of `build/dev` is about 1 GB (1.07 GB on 2026-12-11): the engine's debug
  information (`-g`).
  `build/release`'s has none of it.

**F-b, F-c, F-d.** `dsl-engine/bindings/{python,node,java}`; built into
`build/<preset>/bindings/<language>` ready to import, require or put on a class path.
tests/bindings/run.py runs one program per language in four modes: in memory, in a file
(and reopened), through msqld, and through a PostgreSQL cluster when one is at hand. The
outputs are the same (Python 36 lines, Node 29, Java 57; lines starting with `#` are
the embedded modes' own).

- Python: psycopg's placeholders, every `%` a placeholder or `%%` (in literals too),
  and the types psycopg declares (above).
- Node: a bytea column comes from the C API as its bytes (a Buffer), an element of a
  bytea[] as text.
- Java: a `Proxy` per JDBC interface over its implementation (`Proxies`): a method not
  implemented is `SQLFeatureNotSupportedException` (0A000) instead of a class with
  hundreds of stubs. `DatabaseMetaData` has the driver's and engine's properties; the
  catalog's methods are later.

What the tests met in the engine, not the packages (noted for the engine's stages):
dollar-quoted strings (`$q$...$q$`) are not in the grammar (`E'...'` is now);
arrays have one dimension (table columns since V3 of docs/sql-testing-plan.md).

**V4 (2026-12-06, docs/sql-testing-plan.md).** Errors' DETAIL (F15): `msql_errdetail`,
`msql_stmt_errdetail`; Python's `e.diag.message_detail` (psycopg's), Node's `e.detail`
(node-postgres's), Java's `MemoriaSqlException.getDetail()` and the message's
`"\n  Detail: ..."` line (pgjdbc's). The values matrix (tests/values) found and fixed in the
packages: Python and Node gave a `real` as its float's double (0.10000000149011612, not
psycopg's and pg-types' 0.1); Python returned text where psycopg raises `DataError` (BC,
after 9999, infinite dates and timestamps, `24:00:00`, an interval past timedelta's range);
Node's interval was a plain object, not postgres-interval's (its `toPostgres()` makes it a
parameter again); Java read BC, after 9999 and infinite dates and timestamps as errors,
shifted a timestamptz before 1582 by the Julian calendar's days, dropped a `Time`
parameter's milliseconds, refused `24:00:00`, and gave `Integer[]` for an `int2[]`. Left:
Java's interval is a `String` (pgjdbc's `PGInterval`, a class of pgjdbc's).
