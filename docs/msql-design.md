# msql: the interactive shell, the server, the clients

Status: accepted (decisions taken autonomously on the user's standing instruction of
2026-12-05, "decide by your own recommendation"; M2 confirmed by the user the same day,
other wire formats possibly later). Date: 2026-12-05.

The user's goal: msql, an interactive command-line environment for running queries, on local
databases and on remote ones; then client libraries for Java, Python and JavaScript. The
engine is [sql-engine-design.md](sql-engine-design.md); its databases in files are
[sql-tables-design.md](sql-tables-design.md), T-i.

## 1. Decisions

### M1. One shell, two kinds of connection

`msql` runs statements on a *connection*, which is one of:

| Connection | Given as | What it is |
|---|---|---|
| embedded, in memory | `msql` (no target) | `sql::Database::open()`: gone at exit |
| embedded, a file | `msql app.mdb`, `msql --db app.mdb` | `sql::Database::open(path)` (T-i) |
| remote | `msql postgres://user@host:5433/db`, `msql -h host -p 5433` | the PostgreSQL protocol (M2) to `msqld` or any PostgreSQL server |

The shell's code sees an interface `Connection` (run a statement; its columns with their
types; rows of texts; the transaction's state; the server's notices), so the meta-commands,
the formats and the line editor are one code over the three. Non-interactive use stays as
now: a file or stdin is run statement by statement, and `--format=pipe` is today's output
(the slt oracle's and the tests' form).

### M2. The remote protocol is PostgreSQL's (frontend/backend protocol 3.0)

The engine's dialect is PostgreSQL's, and its catalog has `pg_catalog`'s relations (T-c4).
Speaking PostgreSQL's wire protocol gives, with no client code of ours:

- `psql` against `msqld` (the first conformance test: it is on every machine that has
  PostgreSQL);
- the stock drivers of the three languages the user named: Java's pgjdbc (JDBC), Python's
  psycopg (3) and asyncpg, JavaScript's node-postgres (`pg`); and every tool built on them;
- `msql` against real PostgreSQL servers, with the same shell.

An own protocol (over HRPC, docs/hrpc-transport.md) would be leaner for Memoria's own types,
but every language would need a driver written from nothing. Memoria's types that
PostgreSQL has not (later: Writ values, `any`) go over the protocol as text with their own
type OIDs above 16384 (PostgreSQL's user types' range), as extensions do.

<!-- kb-anchor: docs.msql.transaction_lock -->
### M3. The server: `msqld`, one database, a transaction lock

(2026-12-13: `msqld --data DIR` serves a directory's databases, a client naming one at its
connection: docs/msqld-databases-design.md. What follows is each database's.)

`msqld --db app.mdb --listen 127.0.0.1:5433` serves one database (T-i's file, or memory).
It runs on the reactor (runtimes/reactor, docs/fibers-design.md): one thread, a fiber per
connection, the engine called synchronously between socket reads (the engine is
single-threaded, sql-engine-design D6). Connections share the database as SQLite's do:

- a statement in autocommit runs whole between two others;
- `BEGIN` takes the database: other connections' statements wait (their fibers block) until
  its `COMMIT` or `ROLLBACK`, or fail with `55P03` (lock_not_available) after
  `lock_timeout` (a setting; default 30 s);
- a connection that closes in a transaction rolls it back.

Each connection keeps its own session settings (`search_path`, `DateStyle`, ...) and prepared
statements. Many transactions at once need a branch per session in the engine's storage: not
now (open question 1). A new `--db` file is an OLTP store (`--store oltp`, the default,
docs/msqld-parallelism-design.md P0): each commit durable, no savepoints. A memory store's
file (`--store memory`, or an existing image): `CHECKPOINT` writes the file; `msqld` writes
it at shutdown (SIGINT, SIGTERM) and every `--checkpoint-interval` (default 60 s) when there
were commits.

### M4. The protocol's subset

| Part | Made |
|---|---|
| startup | `StartupMessage` (user, database, options, `application_name`); `SSLRequest` (TLS through OpenSSL, as runtimes/http's `TlsContext`); `GSSENCRequest` refused (`N`); `CancelRequest` (M-c: closes the statement's wait, not a running statement) |
| authentication | `trust` (default on a loopback address), `scram-sha-256` (a role's password, or a password file, `--passwords FILE` of `user:SCRAM-SHA-256$...` verifiers as `pg_authid` keeps them); cleartext and md5 refused. A user that is no role logs in only as the bootstrap superuser (`--superuser NAME`, `postgres` by default) or with `--superuser-for-unknown` (the behaviour before docs/msqld-cluster-design.md, CL4); a role needs LOGIN and the database's CONNECT |
| simple query | `Query`: several statements, each `RowDescription` / `DataRow`s / `CommandComplete`, `EmptyQueryResponse`; an error ends the string (PostgreSQL's implicit transaction) |
| extended query | `Parse` (named and unnamed, parameter types), `Bind` (text and binary parameters and results), `Describe` (statement, portal), `Execute` (row limits: portal suspended), `Sync`, `Close`, `Flush` |
| messages | `ParameterStatus` (`server_version` "17.0 (Memoria SQL)", `server_encoding`/`client_encoding` UTF8, `DateStyle` ISO, MDY, `integer_datetimes` on, `standard_conforming_strings` on, `TimeZone` UTC, `IntervalStyle` postgres, `application_name`), `BackendKeyData`, `ReadyForQuery` with `I`/`T`/`E`, `ErrorResponse` and `NoticeResponse` with S/V/C/M fields (SQLSTATE: the engine's) |
| later | `COPY` (open question 2), `LISTEN`/`NOTIFY`, replication, function calls |

Types: a result column's type OID and size are PostgreSQL's for the engine's types (`bool`
16, `int2` 21, `int4` 23, `int8` 20, `float4` 700, `float8` 701, `numeric` 1700, `text` 25,
`varchar` 1043, `bpchar` 1042, `bytea` 17, `date` 1082, `time` 1083, `timestamp` 1114,
`timestamptz` 1184, `interval` 1186; `unknown` 705). Text format is the engine's `format()`
(PostgreSQL's output already, the slt corpus's oracle); binary format for the fixed-size
types and `text`/`bytea`/`numeric`, as drivers ask for them (pgjdbc for parameters). The
catalog gains `pg_type` (the rows of these types) and `pg_class.oid`/`pg_attribute`'s type
OIDs, which drivers read for metadata.

### M5. The shell

- **Line editing of our own**, not GNU readline (GPL-3, Memoria is Apache-2.0) nor libedit
  (not installed): raw mode over termios, moves by character and word, `Home`/`End`,
  `Ctrl-A/E/K/U/W/L`, history (`~/.msql_history`, up/down, `Ctrl-R` search), a statement of
  many lines (the prompt `=>` then `->`, as psql), `Ctrl-C` drops the line, `Ctrl-D` on an
  empty line ends. When stdin is not a terminal it reads lines plainly.
- **Output**: psql's aligned table by default (headers, `+` corners off, `(n rows)`),
  `\x` expanded records, `\pset format aligned|unaligned|csv|json`, `\t` tuples only, `\timing`,
  a pager for results taller than the terminal (`$PAGER`, `\pset pager`).
- **Meta-commands** (psql's names where psql has them): `\q`, `\?`, `\h`, `\c target`,
  `\conninfo`, `\d [name]`, `\dt`, `\di`, `\dv`, `\dn`, `\i file`, `\o file`, `\echo`, `\set`,
  `\timing`, `\x`, `\pset`, `\e` (later), `\checkpoint` (the embedded connection's
  `CHECKPOINT`). `\d` reads `information_schema` and `pg_catalog` over the connection, so it
  is one code for local and remote. `\c`'s words are psql's (`'...'` and `"..."` parts, the
  quotes dropped); connected to a server, `\c DBNAME [USER [HOST [PORT]]]` is another of its
  databases unless the word is a connection string or has a `/` (a file then: `./name`);
  `-` and no word: the current one again; `''`: memory (A-R6, 2026-12-13). Short options
  go together as getopt's (`-Atq`).
- **Errors**: `ERROR:  message` and the SQLSTATE as psql prints them (`\set VERBOSITY`),
  the position of a parse error under the line.

### M6. Code

- `dsl-engine/pgwire/` (library `MemoriaPgWire`, OpenSSL): `messages.hpp` (the protocol's
  messages, encode and decode, both sides; framing), `scram.hpp` (SCRAM-SHA-256, RFC
  5802/7677, both sides; PostgreSQL's stored verifier). Unit-tested on byte sequences
  captured from PostgreSQL and psql.
- `dsl-engine/msql/`: the shell: `connection.hpp` (M1's interface; `EmbeddedConnection`,
  `RemoteConnection` over a socket, blocking), `line_editor.cpp`, `format.cpp`, `meta.cpp`,
  `msql.cpp`.
- `dsl-engine/msqld/`: the server on the reactor.

### M7. The client libraries

With M2 the three languages have drivers. "Client libraries" are then two things, made after
`msqld` works with psql:

1. **Conformance**: test suites that run each stock driver against `msqld` (pgjdbc,
   psycopg 3, node-postgres): connect, simple and prepared queries, parameters of every
   type, transactions, errors with their SQLSTATEs, metadata (`DatabaseMetaData` reads
   `pg_catalog`). What fails is fixed in `msqld` and the catalog, not in the drivers.
2. **Packages of our own**, thin: `memoria-sql` for Maven, PyPI and npm, each a dependency on
   the stock driver plus Memoria's own: the embedded engine in-process (a C API over
   `sql::Database`, `memoria/sql/capi.h`; Java through the FFM API, Python as a CPython
   extension, Node through N-API), the type mappings of Memoria's extensions, and `msqld`'s
   connection defaults. In-process use is SQLite's model and what the user's engine is for
   (a local DBMS, "à la SQLite"); remote use goes through the stock driver unchanged.

## 2. Stages

| Stage | Content | Done when |
|---|---|---|
| M-a | the shell over the embedded connection: line editor, formats, meta-commands, history | its tests (a pty-driven session; formats against psql's outputs) (done 2026-12-05: "M-a as built") |
| M-b | the protocol's messages and SCRAM | unit tests on captured bytes (done 2026-12-05: "M-b as built") |
| M-c | `msqld`: startup, auth, simple and extended query, the transaction lock, TLS | `psql` runs the slt corpus's statements against it with PostgreSQL's outputs (done 2026-12-05: "M-c as built") |
| M-d | `msql` remote | `msql` against `msqld` and against a PostgreSQL cluster (pg-oracle.sh's) (done 2026-12-05: "M-d as built") |
| M-e | conformance of pgjdbc, psycopg, node-postgres | their suites green (asyncpg added; the core paths done 2026-12-05: "M-e as built"; the catalog, metadata, cursors, notices and positions 2026-12-06) |
| M-f | `memoria/sql/capi.h`; the Java, Python, JS packages | each language's tests, embedded and remote (done 2026-12-06: docs/sql-capi-design.md, "As built") |

**M-a as built (2026-12-05).** `dsl-engine/msql/`: `connection` (M1; the embedded one),
`scanner` (where statements end: quotes, `E''`, dollar quotes, comments, parentheses),
`printer` (aligned, expanded, unaligned, CSV, JSON), `line_editor`, `shell` (the loop,
prompts with `%R` and the transaction's `*`/`!`, the meta-commands of M5 and `\ir`, the
pager), `main` (psql's options: `-c`, `-f`, `-v`, `-1`, `-o`, `-q`, `-A`, `-t`, `-x`, `-F`,
`-P`, `--csv`; `--db`; `--parse` kept). The engine gained `Statement::tag()` (PostgreSQL's
command tags), `pg_type_oid`/`pg_type_len`, `sql_message`, and PostgreSQL's rule that an
error in a transaction aborts it when the statement fails to parse or bind too.

Tests (label `msql`): `tests/msql/formats.sql` against psql's own output
(`tests/msql/psql-oracle.sh` writes `formats.expected` with psql in a temporary cluster):
byte for byte, every type's alignment, multi-line and wide values, NULL display, expanded,
tuples only, unaligned, CSV, command tags of DML with `RETURNING`, DDL, transactions and
savepoints, a failed transaction's `COMMIT` (`ROLLBACK`); `meta.msql` (msql's own
expected: `\d` and its kinds, `\c` to a file and back, `\checkpoint`, `\o`, `\g`, `\r`,
`\ir`); `msql.terminal` (`pty_session.py`: prompts, a statement of two lines, history,
editing keys, Ctrl-C, Ctrl-R, the prompt in a failed transaction, Ctrl-D, the history file).

Differences from psql that remain: an error's `LINE n:` and caret (S-a gave errors their
positions) show the failing statement alone where psql shows the whole `-c` text; `\d NAME` shows columns, nullability, indexes (no defaults,
collations, `numeric(p,s)`: `information_schema`'s `data_type`); no `:var` interpolation,
`\watch`, tab completion (`\copy` since F58 C2, docs/sql-copy-design.md). A DML statement's `RETURNING` columns are known after it
runs (its binding is at execution): M-c binds them at `Parse`, for `Describe`.

**M-b as built (2026-12-05).** `dsl-engine/pgwire/`: `Writer`/`Reader` (a message built and
read; a read past the body's end fails, not overruns), `FrameBuffer` (bytes in, whole
messages out; lengths out of bounds an error: below 4, above 1 GiB, a startup message above
10000 bytes), a function per message to encode and one per message a side receives to
decode. `Notice` keeps its fields in their order, so an `ErrorResponse` re-encodes as
PostgreSQL sent it. SCRAM: `ScramServer` (from a verifier as `pg_authid` keeps it; refuses
channel binding's `p=`, a changed nonce, a wrong proof, comparing in constant time),
`ScramClient` (checks the server's signature), `scram_verifier` (PostgreSQL's text).

Tests (`unit`, `[pgwire]`): `tests/unit/data/pgwire/` holds three connections between psql 19
and PostgreSQL 19 captured by a proxy (trust and a simple query with an error; the extended
protocol with `\bind`, `\parse`, `\bind_named` and a Bind error; SCRAM-SHA-256). Each
message decodes and re-encodes to the same bytes; the bytes split one by one frame the same;
given the captured nonces, the server computes PostgreSQL's server-first and server-final
messages and the client psql's client-final; a wrong password and a tampered nonce fail.

**M-c as built (2026-12-05).** `dsl-engine/msqld/` (made when `MemoriaPgWire` and runtimes/http
are: the top-level CMakeLists.txt calls `memoria_msqld_target()` after runtimes, and pgwire
links the OpenSSL runtimes found):

- `server` — `Server` (the database, the transaction lock as a fiber mutex and condition,
  sessions by process id for `CancelRequest`, checkpoints every `--checkpoint-interval` when
  there were changes and no transaction holds the database) and `Session` (a connection's
  fiber, 8 MiB stack: startup with `SSLRequest` to `http::TlsStream` (ALPN `postgresql`),
  `GSSENCRequest` refused, `NegotiateProtocolVersion` for 3.x and `_pq_.` options, trust or
  SCRAM-SHA-256 with an unknown user's exchange failing as a wrong password's; the
  startup's parameters and `options`' `-c` pairs as the session's settings, unknown names
  ignored; simple and extended query; implicit transactions around a Query's several
  statements and an extended batch, PostgreSQL's: an error rolls the batch back, `BEGIN` in
  it makes it explicit; an extended batch's error skips to `Sync`).
- The lock: the first statement takes it, `ReadyForQuery` with no transaction open releases
  it; others wait to the session's `lock_timeout` (0: `--lock-timeout`, 30 s) then fail with
  55P03; a `CancelRequest` ends a wait with 57014; a connection that ends in a transaction
  rolls it back. `SET` and `SHOW` run without it.
- `binary` — PostgreSQL's binary formats of the engine's types, results and parameters
  (numeric through its base-10000 digits).
- `main` — options (`--db`, `--listen`, `--passwords` of `user:SCRAM-SHA-256$...` lines,
  `--make-verifier`, `--tls-cert`/`--tls-key`, `--trust` for a non-loopback address
  without passwords), "msqld: listening on HOST:PORT"; SIGINT and SIGTERM blocked in the
  reactor's threads and taken by `sigtimedwait` (runtimes/reactor: `io_getevents`'s
  `-EINTR` is now retried), the database written at the end.

The engine gained a session's settings (lib/settings.cpp: PostgreSQL's parameters it
knows — read-only ones, ones it follows only one value of (`DateStyle` ISO, MDY,
`IntervalStyle`, `client_encoding` UTF8), free ones; `SET`, `RESET`, `SHOW`, numbers in
`SET`; `Database::settings`/`set_settings`/`set`/`show`/`reported`), `transaction_status()`,
`Statement::param_count`/`param_type`, and a DML statement described on demand before it
runs (its parameters' types and `RETURNING`'s columns: `describe_dml`, bound to the point
before its reads and writes; asked only by a protocol's `Describe`, so a one-off DML
statement binds once as before). `TimeZone` is kept and reported as given; values are
shown in UTC.

Tests (label `msqld`): `msqld.psql` — psql runs tests/msql/formats.sql against msqld, its
output byte for byte PostgreSQL's (formats.expected); `msqld.protocol` — a client of the
protocol in Python (`tests/msqld/msqld_test.py`): startup's ParameterStatus, text results
and type OIDs, implicit transactions, failed transactions, SET's ParameterStatus,
Parse/Describe/Bind/Execute with binary results and parameters of each type, `RETURNING`
described before it runs, portals in pieces, a failed batch rolled back, named statements
and Close, the lock's timeout, `CancelRequest`, a dropped connection's rollback,
NegotiateProtocolVersion, the file read back after a restart, SCRAM (right, wrong, unknown
user), TLS.

Not made: concurrent transactions (open question 1), `COPY`. (Made since: the catalog's
`pg_type` and the OIDs drivers read, P-d and P-e; a Parse's declared parameter types
steering inference, M-f; `statement_timeout`, docs/sql-interrupt.md.)

**M-d as built (2026-12-05).** `dsl-engine/msql/remote.cpp` (built with `MSQL_REMOTE` when
pgwire is): a blocking connection as libpq's — TCP or a Unix socket (`DIR/.s.PGSQL.PORT`),
`sslmode` disable/allow/prefer (the default)/require/verify-ca/verify-full (OpenSSL, ALPN
`postgresql`, `sslrootcert`), trust, cleartext, md5 and SCRAM-SHA-256 (the server's signature
checked), the password from the target, `PGPASSWORD`, `~/.pgpass` (`PGPASSFILE`) or asked on
the terminal; `PGHOST`, `PGPORT`, `PGUSER`, `PGDATABASE`, `PGSSLMODE`, `PGAPPNAME`,
`PGOPTIONS`; Ctrl-C while a query runs sends a `CancelRequest` (from the signal handler,
async-signal-safe); `COPY` in both directions (since F58 C2: COPY FROM STDIN's data from the script, the
terminal or stdin; `\copy` with the client's files). `conninfo.cpp`: URIs
(`postgres://user:pw@host:port/db?k=v`, percent-decoded, `[v6]` hosts) and `key=value`
strings (quoted values, a connection string in `dbname`), and libpq's `LINE n:` with the
caret under an error's position (its cuts of lines wider than 60 columns). msql's options
`-h`, `-p`, `-U`, `-d`, `-w`, `-W`; `\conninfo` as psql's with the TLS line and the server's
version; a failed connection's message in libpq's form.

Tests: `msqld.msql_remote` (`tests/msqld/msql_remote_test.py`) — msql against msqld prints
PostgreSQL's output of formats.sql, a URI's parameters, SCRAM with `PGPASSWORD` and
`~/.pgpass`, a wrong password, TLS (`require`, `verify-full` against the test's
certificate); against a temporary PostgreSQL cluster (when its server is installed) the
same output, and errors on stderr byte for byte as psql's (`LINE`, the caret, a cut line,
wide characters).

**M-e as built, the core paths (2026-12-05).** `tests/drivers/`: `setup.sh DIR` fetches
pinned stock drivers once (psycopg 3.3.9 over libpq, asyncpg 0.32.0, node-postgres 8.23.1,
pgjdbc 42.7.15; into `build/dev/drivers`), `run.py` runs a driver's test against a
temporary PostgreSQL cluster and against `msqld` — one test, PostgreSQL's expectations —
and CTest's `drivers.*` (label `drivers`) skip when the drivers are not fetched. Each test:
a row of every type through text and binary parameters and results (pgjdbc's server-prepared
statements, asyncpg's binary formats), NULLs, parameter types inferred, update counts,
`RETURNING` and generated keys, named statements reused, batches, large results and portals
read in parts (fetch size, cursors), transactions and savepoints, errors by SQLSTATE and the
aborted transaction's 25P02, several statements in one Query, pipeline mode (psycopg), a
pool of sessions side by side (node-postgres), `SET`/`SHOW` and `ParameterStatus`.

What the drivers found: a bound `bytea` or untyped parameter kept a view of the caller's
buffer (copied now, as strings were); `client_encoding` names compared as PostgreSQL's
`clean_encoding_name` (asyncpg sends `'utf-8'`); `DEALLOCATE [PREPARE] name | ALL`
(psycopg's after DDL): msqld's session drops its named statements and their portals. Since
2026-12-06 (docs/sql-testing-plan.md, V0) the engine has SQL's `PREPARE` / `EXECUTE` /
`DEALLOCATE`, and msqld adds its named protocol statements to the session's prepared
statements (`Database::add_prepared`): one namespace, as PostgreSQL's (`EXECUTE` runs a
Parse's statement, Bind a `PREPARE`'s, a name is taken once).

Done since (2026-12-06): `DatabaseMetaData` (docs/sql-pg-compat-design.md, P-d and P-e: the
dumps of pgjdbc's metadata from PostgreSQL and from msqld are the same), an error's position
`P`, the engine's `NOTICE`s and SQL cursors (docs/sql-session-messages-design.md, S-a..S-c:
psycopg's named cursors).

## 3. Open questions

1. Concurrent transactions in `msqld` (a branch of the store per session, conflicts at
   commit): needs the storage's snapshots per session (sql-tables-design T7's store).
2. `COPY FROM STDIN` / `TO STDOUT` (psql's `\copy`, drivers' bulk loads): the engine's bulk
   insert path (`append_rows`) is there; the protocol's part is M4's "later".
3. Roles and privileges: `msqld` authenticates users but every user may do everything
   (T7: no roles yet).
