# Interrupting a running SQL statement

Status: accepted, implemented with M-R20 (2026-12-10).

## The problem

A statement runs to its end once started. Three users need it stopped:

- datascope's MCP servers (docs/memoria-review.md, M-R10): every HTTP session's requests run
  on one worker thread, so an endless query, such as a recursive CTE without a bound, blocks
  every session and `stop()`. `notifications/cancelled` is ignored.
- `statement_timeout`: accepted by SET and ignored (docs/sql-ctr-review.md, Q-R16).
- A protocol's cancel: pgwire's CancelRequest. It needs the server to read the cancel while
  the statement runs. msqld runs statements on the reactor fiber of the connection, so this
  stays open (see below).

## The model

An interrupt is a flag that another thread may raise, plus a deadline. The engine polls both
while a statement runs. When either has fired, the statement fails with PostgreSQL's
SQLSTATE 57014 `query_canceled`:

- "canceling statement due to user request" when the flag was raised;
- "canceling statement due to statement timeout" when the deadline passed.

The failure is an ordinary error, so the usual rules for an error apply. In a transaction it
aborts the transaction (25P02 until ROLLBACK). Outside one, the statement's writes are rolled
back.

### API (`sql::Database`)

- `std::shared_ptr<Interrupt> interrupt() const`: the database's interrupt. Any thread may
  call `request()` on it.
- `Interrupt::request()`: fails one statement, the one running or, when none runs, the next
  one. The failure consumes the request.
- `Interrupt::clear()`: drops a request that was not consumed. A server that follows
  PostgreSQL's rule, under which a cancel reaching an idle session is lost, calls it before a
  statement. Clearing is not done at each statement's start, because a request racing with
  that start would be lost.
- `Interrupt::set_budget(ms)`: a deadline for every following statement, measured from its
  start (0: none). `statement_timeout`, when set, is the deadline when it is earlier.

### Laws

- **I1 bounded.** A statement started with a budget `b` fails with 57014 within `b` plus one
  poll interval. Every row source polls, so a statement that produces no row output polls
  too.
- **I2 request.** `request()` on another thread while a statement runs makes it fail with
  57014 within one poll interval.
- **I3 one statement.** A `request()` with no statement running fails the next statement,
  and only that one; after `clear()` it fails none.
- **I4 rollback.** A cancelled statement leaves the data as a failed statement does.

### Where the engine polls

The executor's context (`Ctx`) counts ticks. A tick is one row a source gives:

- a table scan;
- an index fetch;
- a VALUES row;
- a join pair;
- a recursive CTE's iteration and row;
- a work-table row;
- a lookup;
- a set-returning function's row (generate_series, unnest);
- a lateral or apply step.

Every 1024 ticks it reads the flag (one relaxed atomic load) and the clock. The cost on the
hot path is an increment and a predictable branch per row. A JIT fragment reads its input from
an interpreted row source, and that source polls.

A write ticks too (P-R4, docs/parallelism-review.md): UPDATE's and DELETE's rows read, found
and written, INSERT's (ON CONFLICT's) rows checked and written, a batch of 1024 appended rows.
A row written costs microseconds, not nanoseconds, so a write polls every 32 ticks
(`Ctx::due_write`): at 1024 a long UPDATE ran 13 ms between two polls, past a statement
slice (msqld's 500 us). Before, a write polled nowhere: statement_timeout and a cancel
waited for its end. Its cost (build/release `msql -f`, callgrind, 200000 rows inserted,
updated and deleted in memory): 86 368 183 242 instructions before, 84 361 407 564 after
(the batches of 1024 rows cost less than one of 200000).

Cost: build/release `sql_bench 100000 <query>` under callgrind (`--toggle-collect=*q_run*`,
MEMORIA_SQL_JIT=off). The "before" build has the poll compiled out.

| query | before | after | per row of a |
|---|---|---|---|
| scan | 88 078 256 | 88 680 797 (+0.68%) | +6.0 |
| join | 262 331 041 | 263 548 711 (+0.46%) | +12.2 |
| recursive | 311 604 214 | 313 010 436 (+0.45%) | +14.1 per iteration |

A first form, `LOGOS_TRY_VOID(ctx.tick())` returning an `Expected<void>`, cost 8.0 per scanned
row. The test `ctx.due()`, a masked counter, is cheaper.

## datascope

`McpOptions::query_budget` sets a budget for each request's statements. The default is 60 s;
0 means none.

`SqlDatabase::interrupt()` is sticky for a run: once requested, it fails the running statement
and every later statement of the same `run()` or `stream()`. A new request resets it.

- **HTTP:** `notifications/cancelled` with a `requestId` is taken on the reactor, never queued
  behind the worker.
  - If that request is running, its session's interrupt is raised. The answer is a tool error
    with SQLSTATE 57014.
  - If the request is still queued, it is answered without running: JSON-RPC error -32800,
    "Request cancelled" (LSP's code; MCP defines none).
  - An unknown id does nothing.
  - Modern-era requests share one conversation, so their ids are not scoped to a client: a
    cancel names whichever request has that id.
- **stop():** raises the interrupt of what is running. What is queued is answered without
  running. Then it waits for the worker.
- **stdio:** the transport runs one request at a time, so only the budget applies there.

The SQLite build (core only) uses SQLite's progress handler, polled every 1000 VM steps, with
the same flag. There the deadline bounds a whole run, not each statement.

Tests:

- tests/unit/sql_test.cpp, "a running statement is interrupted": laws I1 to I4 and
  `statement_timeout`.
- tools/datascope/tests/mcp_http_test.cpp, `mcp_http_interrupt`: the budget,
  cancellation of a running and of a queued request, `stop()`, and another session that
  still answers.

## Open

- msqld's CancelRequest: the statement runs on the connection's reactor fiber without
  yielding, so the cancel connection is not read until the statement ends. It needs either
  a statement run off the reactor or a yield in the poll. That is a server design change and
  stays with msqld.
