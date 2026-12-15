# SQL: a query's rows streamed to the client

Status: accepted 2026-12-13 (the user: «Делай потоковую отдачу результатов»).
Origin: msqld's memory measurements (docs/msqld-cache-budget-design.md, "A server's
memory"). There, `SELECT *` of 3M rows held 314 MiB in the server, whether the client read
fast or not at all.

## Why

`Statement::step()` runs the statement on its first call and keeps every row it makes in
`Rows`. Only then does it give them out one by one. A server that sends rows as `step()`
gives them still holds the whole result: its memory per session is the size of the
session's result. PostgreSQL sends a row as the executor makes it and waits on the socket
when the client's buffer is full, so a slow client slows its query instead of growing the
server.

## The API

```cpp
class Statement {
    // Rows given to `sink` as the plan makes them: SELECT, EXPLAIN, SHOW are
    // not kept. Other statements run as step() runs them, and their rows
    // (RETURNING, FETCH) go to `sink` after the run.
    using RowSink = std::function<Expected<void>()>;
    Expected<void> stream(const RowSink& sink);

    // Held by a sink while it blocks (a socket write): the engine's thread
    // state is set aside, as at a statement's yield (P6), and other
    // statements of the thread run meanwhile.
    class Suspension;
};
```

- In the sink, `column(i)` is the current row's value. It is valid until the sink returns.
- After a sink's `Suspension` the row's values are not read again. The sink formats the row
  first and then blocks.
- `stream()` after some `step()`s (a portal suspended at `max_rows`, then run to its end)
  gives the rows left.

## Laws

- **S1.** The sink gets the rows `step()` would give, in the same order, each once. Tested on
  the same statements both ways.
- **S2.** The command tag counts the rows the sink got (`SELECT n`).
- **S3.** A streamed SELECT keeps no result rows in the engine. Its memory is the plan's
  operators' own: a sort's, a hash's, a group's (docs/msqld-cache-budget-design.md, the next
  step after this one).
- **S4.** An error after some rows: those rows were given, and `stream()` returns the error.
  The statement fails as any failing statement does (its transaction aborts). PostgreSQL's
  client sees the same: DataRows, then an ErrorResponse.
- **S5.** A sink's error ends the run with that error, as S4. A client gone mid-result ends
  the statement at its next row.
- **S6.** A suspension in the sink is a yield. The thread's other sessions run, and the
  statement's snapshot stays announced, so its blocks stay. A cancel or a `statement_timeout`
  is seen at the next row.

## msqld

- Simple Query, and Execute with `max_rows` 0: `stream()`. Rows are flushed every 64 KiB
  under a `Suspension`, so the flush waits on the socket.
- `COPY ... TO STDOUT` (X-R2): its query's rows are formatted as they are made, through the
  inner statement's sink, and each CopyData is flushed under a suspension.
- Execute with `max_rows` > 0, a suspended portal, cursors (DECLARE/FETCH), and the
  embedded API (`step()`) were as before, the rows kept. Since SS6c
  (docs/session-store-design.md 7.3.3) they take their rows from a producer fiber a batch
  at a time.

## Costs

A row streamed is copied once into `current`, where `step()` encoded it into `Rows` and
decoded it back.

Probe: `sql streaming: cost probe` in tests/unit/sql_streaming_test.cpp (hidden; build/dev,
-O2; `perf stat -e instructions:u`). It reads `SELECT k, s FROM t` over 1M rows, an int and
a 32-character text, and formats each value as msqld does:

| mode | instructions | per row over `none` |
|---|---|---|
| none (the table made, nothing read) | 31,184 M | |
| `step()` | 33,629 M | 2445 |
| `stream()` | 32,875 M | 1691 |

Streaming saves 754 instructions a row (31%) and the result's buffer.

Measured on msqld (3M rows, about 243 MB of DataRows): a client that does not read added
+0.1 MiB to the server, where it was +314 MiB. A fast client (psql) took 4.4 s with no
growth, and another session was served while the slow one waited.
