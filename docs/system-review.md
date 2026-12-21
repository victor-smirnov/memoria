# Series 9: adversarial review of the whole system

Status: done 2026-12-14 (started 2026-12-13) (the user: «выполни еще 10 раундов adversarial
testing для всей системы»). Ten rounds, X-R1 to X-R10. Each round tries to break what one
part of the system promises, through its laws, its inputs, its failures and its
concurrency. It fixes what breaks, with a test, and logs what held.

## X-R1. work_mem and released strings (docs/sql-work-mem.md, W1–W5)

- **Defect 1:** a temporary file that could not be made gave `could not create temporary
  file: No such file or directory`, naming neither the directory nor what decides it.
  **Fix:** the message names the directory. DETAIL says which operators write there. HINT
  names TMPDIR (/tmp when unset) and work_mem. Tested, with the session going on after it.
- **Defect 2:** a file system without `O_TMPFILE` (EOPNOTSUPP, EISDIR, EINVAL) could not
  spill at all. **Fix:** a named file from `mkostemp`, unlinked at once.
- Held:
  - **Every column type spilled.** 17 types at 64kB against 1GB, each through a sort both
    ways, a partitioned GROUP BY and a batched join (test `X-R1, every type spilled`).
    - The types: smallint, bigint, real, float8 with NaN, -0, ±Infinity; numeric with NaN,
      Infinity and long negatives; varchar, char(6) with its pads, bytea, boolean, date,
      timestamp, timestamptz, interval, oid, jsonb, int[], text[].
    - NULLs in every column.
  - **DML over spills, under ASan.** INSERT … SELECT with ORDER BY, GROUP BY and a join,
    UPDATE … WHERE IN (subquery ORDER BY) and CREATE TABLE AS … GROUP BY, all at 64kB. The
    tables equal those made at 1GB (EXCEPT ALL both ways).
  - **No path runs DML with released strings.** There is no EXPLAIN ANALYZE and no writable
    CTE (the parser refuses both). DECLARE goes through its own path.
  - **statement_timeout mid-merge and mid-partition** cancels the statement (57014) within
    the slice, the session goes on, and no file stays open.
  - **A transaction around a spilled query** goes on after it.

## X-R2. Streamed results against slow, gone and signalled clients (docs/sql-streaming-results.md)

- **Defect 3:** `pg_terminate_backend` did not end a session blocked writing a streamed
  result to a client that does not read. The session stayed `active` with its snapshot
  announced, so its blocks stayed. Its cancel waited for a next row that never came.
  **Fix:** a session marks itself while in `flush()`'s write, and `terminate()` closes the
  connection of such a session. The write fails, the statement ends and the session ends:
  PostgreSQL's ProcessClientWriteInterrupt. Tested in msqld's protocol test.
- **Defect 4:** `COPY ... TO STDOUT` ran its query whole, its rows kept, before sending the
  first. 3M rows to a client that does not read took 256 MiB. **Fix:** `run_copy_to`
  formats each row as the query makes it, through the inner statement's row sink, so
  COPY's query streams and releases its strings (W1). A query whose rows are kept
  otherwise is sent after its run. Now +2.5 MiB. Tested; an error mid-COPY comes after the
  rows sent, as in PostgreSQL.
- Held:
  - A client gone mid-stream (RST) ends its session within 2 s.
  - `pg_cancel_backend` and `statement_timeout` on a session blocked writing take effect
    when the client reads again (57014 after its rows). PostgreSQL does the same: a query
    cancel is not processed during a blocked send.
  - A write transaction streaming to a slow client keeps the branch's writer. Another
    writer's `lock_timeout` ends its wait with 55P03 and the DETAIL naming the writer.
  - The server stops within 2.2 s with a session blocked writing.

## X-R3. msqld under mixed load, on build/tsan

The load (tests/msqld/stress_test.py, ctest `msqld.stress`, 20 s; run here for 120 s on
build/tsan):
- msqld on six threads over two databases, at work_mem 64kB;
- ten sessions running sorts, aggregates and joins that spill, updates, md5 over the
  table, and top-N;
- three clients streaming a sorted result, then reading it or vanishing with an RST;
- one session sending `pg_cancel_backend` and `pg_terminate_backend` at random active
  sessions, switching `msql_set_domains`, and reading `msql_caches`.

- **Defect 5** (data race, reported by TSan):
  - `pg_terminate_backend` ran `goodbye()` on the session's thread. That wrote the FATAL
    into the session's output when it was "waiting", while its statement ran on another
    worker thread and wrote its own error into the same buffer.
  - `closing_` and `ending_`, plain bools, were read by `check_client()` on the server's
    thread.
  - **Fix:** `goodbye()` writes the FATAL itself only to an idle session, whose fiber waits
    for the client on that thread. A session waiting or running is cancelled, and its
    statement's error becomes the FATAL on its own fiber (`error()`: `stopping_` or
    `terminating_`). `closing_` and `ending_` are atomic. After the fix: 120 s on
    build/tsan with no report, and the P-R10 terminate tests still pass.
- Held:
  - Every error was one the load causes (57014, 57P01, 55P03).
  - Every result had its row count.
  - The table had its 60,000 rows after the load.
  - The server stopped with exit code 0.
- Seen: `memoria_capi_tests` does not link on build/asan or build/tsan. The sanitizer's
  runtime is not first in its library list, so test discovery fails. Left for X-R8.

## X-R4. LIMIT, OFFSET and FETCH FIRST over top-N

- **Gap 6:** `FETCH FIRST n ROWS WITH TIES` (PostgreSQL 13+, SQL:2008) was a syntax error.
  **Done:**
  - Grammar: a node `FETCH_TIES`. The TOM field slots are all taken, so this is a node
    code, not a field.
  - `Query::with_ties`.
  - The Limit node holds the ORDER BY keys. Past the n-th row it gives the rows equal to
    that row on them (NULLs equal, as the sort orders them), then stops.
  - Errors as PostgreSQL's: no ORDER BY gives 42601, a NULL count gives 2201W, a negative
    count gives 2201W.
  - A sort under WITH TIES is not bounded (top-N would drop the ties past the bound). That
    is PostgreSQL's choice too: `compute_tuples_needed` is -1.
  - Tested against the whole sort: six orders (NULLs, NaN, expressions, keys not
    selected), nine bounds, in memory and spilled at work_mem 64kB. Also DISTINCT, UNION
    ALL, FETCH FIRST ROW, the errors, a scroll cursor over it, and a correlated subquery
    with it.
- Held (as PostgreSQL):
  - `LIMIT 2.6` rounds to 3.
  - OFFSET at int8's maximum does not overflow the top-N bound.
  - `LIMIT NULL` and `LIMIT ALL` give every row.
  - A negative LIMIT or OFFSET is 2201W / 2201X.
  - `LIMIT (SELECT 2)` works.
  - FETCH BACKWARD after FETCH ALL on a scroll cursor gives the last row.

## X-R5. msqld killed mid-write, restarted

The load (tests/msqld/crash_test.py, ctest `msqld.crash`, 6 rounds; run here for 25 rounds):
- msqld on four threads, two databases, `--cache-budget 8` (evictions mid-write);
- eight writers: transfers between accounts with a log row, log rows of up to 40 kB, and
  updates of a tenth of the notes with a string_agg of them;
- one session doing DDL: DROP + CREATE TABLE + CREATE INDEX + INSERT in one transaction,
  DROP TABLE, ALTER TABLE ADD COLUMN, CREATE and DROP DATABASE;
- `SIGKILL` at a random moment, 0.3 to 2.5 s in, then a restart.

After each restart:
- every acknowledged commit is there;
- no row of a statement never sent is there;
- the balances' sum holds, so no transaction is half-applied;
- the indexes agree with their tables;
- `nextval` is past every row's value and never goes back;
- acknowledged CREATE/DROP TABLE and DATABASE stand. An unacknowledged one is either way,
  as a whole.

Result: no defect.
- Recovery takes 0.02 to 0.07 s.
- Temporary tables are gone after the restart (`pg_class` has no `t` rows), and their
  space is reused: the data file grew once, 23 to 40 MB, then stayed.
- Spill files leave nothing in TMPDIR (O_TMPFILE).
- A WITH HOLD cursor ends with its session.

The checker's first version reported false losses of databases (in-flight DDL cleared
before the check); fixed in the checker, not the server.

## X-R6. msqld against malformed clients (protocol fuzzing)

The fuzzer (tests/msqld/fuzz_test.py, ctest `msqld.fuzz`; run here for 1,500 connections
on build/asan, and 20,000 binary parameters):
- startup packets of bad versions and lengths, cancel requests with random keys, and SSL
  or GSS requests followed by junk;
- frames mutated, of bad lengths, and random bytes;
- Parse, Bind and Execute with random parameter types, counts, formats and bytes;
- COPY FROM with junk data, a CopyFail, or a query inside the copy;
- deep or odd SQL;
- binary parameters of all 51 types the server knows: random bytes, and array, numeric
  and jsonb headers.

The oracle:
- the server stays up and a monitor session answers;
- a connection ends closed or still answers `ROLLBACK; SELECT 4242`;
- no sanitizer or assertion report.

- **Defect 7:** frames had one limit, 1 GiB, for every type.
  - A Sync, Describe, Terminate, ... declaring a megabyte was waited for. PostgreSQL's
    `SocketBackend` closes such a connection at once: PQ_SMALL_MESSAGE_LIMIT is 10000
    bytes for S, H, D, C, E, X, c and f.
  - A length of exactly 1 GiB passed. PostgreSQL's limit is MaxAllocSize - 1.
  - A negative length was reported as 4294967295.
  - **Fix:** `pgwire::FrameBuffer::next(..., frontend)` takes the per-type limit, the large
    one being `(1 << 30) - 2`, and prints the length signed. msqld's sessions read with
    `frontend`.
  - The limit's first version applied to every reader. msql's remote client reads the
    backend's messages through the same buffer, and there 'D' is a DataRow, not a
    Describe, so a 100 kB row closed msql's connection. values.matrix caught it.
  - Unit-tested both ways in pgwire_test.
- Held:
  - No crash, hang or ASan report.
  - A connection still open after junk either answers or waits for a declared length not
    yet sent, as PostgreSQL does. The server does not reserve that length (RSS flat).
  - Binary parameters give their PostgreSQL error codes (22P03, 22021, 22008, 54000, and
    0A000 for arrays of more than one dimension). A jsonb of an unknown version is
    XX000, as PostgreSQL's `elog`.

## X-R7. msqld at the limits of its process

Tests: tests/msqld/resources_test.py (ctest `msqld.resources`) and a unit test of the
SQL state of a store's error.

- **Defect 8:** at the limit of descriptors (RLIMIT_NOFILE 128) the server **terminated**.
  - A session's statement on a thread opens that thread's read context, a file per
    database. Its open threw at EMFILE from the session's fiber, which ends in
    `std::terminate`.
  - **Fix:** `Storage::refresh` and `remote_pair` return `Expected`, and the store's
    exception is caught at that boundary. The statement fails with 53000 ("could not open
    the database's file for this thread's reads", DETAIL the store's error, HINT
    `ulimit -n`), or 58030 for another cause.
  - Callers propagate it. `exec` fails its transaction, as for a bind error. The read
    context's reader slot is RAII, so a failed open leaves none announced.
- **Defect 9:** the acceptor fiber ended at the first failed `accept` (EMFILE), so after
  descriptors were freed the server took **no connection again**. **Fix:** a failed accept
  is reported to stderr at most every 10 s and retried after 100 ms, as PostgreSQL's
  postmaster does. Only the stop ends the acceptor.
- **Gap 10:** there was no `max_connections`, so connections were bounded only by
  descriptors. **Done:**
  - `--max-connections N` (default 100, PostgreSQL's), shown by `SHOW max_connections`
    and `pg_settings`.
  - A read-only parameter can now take a server value:
    `Database::set_server_parameter`.
  - A connection past N gets FATAL 53300 "sorry, too many clients already" at its
    startup, before authentication.
- **Defect 11:** RLIMIT_FSIZE **killed** the server: SIGXFSZ's default action. **Fix:**
  msqld ignores SIGXFSZ, as PostgreSQL's postmaster does. A write past the limit fails
  with EFBIG: a spill gives 58030 "could not write to temporary file: File too large", and
  the store's growth gives 58030. The session goes on.
- **Defect 12:** a store's error without an SQL tail was XX000 whatever its kind, so a
  full disk at a commit was an internal error. **Fix:** `sqlstate()` maps the error's code:
  OUT_OF_SPACE (ENOSPC, EDQUOT) to 53100, IO to 58030, CORRUPT_DATA to XX001. The code
  survives `with_context` wrapping, which is tested.
- Held:
  - 1,500 connections (`--max-connections 2000`, `ulimit -n 8192`) open in 1.0 s; RSS
    114 MiB; `pg_stat_activity` shows 1,500; after they close, RSS is 89 MiB.
  - A REPEATABLE READ snapshot held over 30 full-table updates grows the file from 22 to
    280 MiB (its versions are kept). After its release, 60 more updates reuse the space:
    the file stays at 280 MiB. The file does not shrink, as PostgreSQL's does not without
    VACUUM FULL.
  - Connections past the descriptor limit wait in the listen backlog, as with
    PostgreSQL. The server does not spin.

## X-R8. The C API and its bindings

- **Defect 13:** `memoria_capi_tests` did not build on build/asan or build/tsan (ASan: "runtime does not
  come first in initial library list"). The sanitizers' options are Core's PUBLIC usage requirements;
  libmsql.so links Core privately, so a program of the C API got none and its sanitized library was
  loaded into an uninstrumented process. **Fix:** the test program takes the build's sanitizer option
  itself (tests/capi/CMakeLists.txt). All 12 capi tests pass on build/asan and build/tsan.
- **Defect 14 (found by the first ASan run of those tests):** each thread that ran a statement left its
  statement lock (`new fibers::mutex`, "the thread's, for its life"): 32 bytes per thread, so a program
  of short-lived threads calling the C API leaked without bound. **Fix:** a thread-local owner frees it
  when the thread ends (made at the thread's first statement, after its fiber scheduler, so destroyed
  before it); LeakSanitizer is clean on the eight-thread test.
- Probed, held (a C program on build/asan: every function with NULL handles and arguments, indexes
  -1/0/past the end/2^30, steps after DONE, a statement used after `msql_close`, `len` cutting a UTF-8
  character, a NUL inside `len`, COPY callbacks calling close, finalize, exec, step and prepare, a
  failing `out`, COPY without streams): MSQL_MISUSE / MSQL_RANGE / NULL / 0 as documented, 55000 inside a
  stream's call, 57014 "COPY to stdout failed: <message>", 0A000 without streams; no ASan report. The
  contract of NULL text and unbound parameters (NULL, as SQLite's) is now written in capi.h.
- Bindings, held: Python, eight threads on one connection (its RLock) running point reads, updates and
  half-read cursors, 0 errors; calls after `close()` raise InterfaceError (08003), a statement's rows
  already read stay readable, GC after close is clean; a COPY source or sink raising gives 57014 with
  the exception as `__cause__`. Node, 502 queries in flight at once (one 22012 among them, the rest
  right), queries pending at `close()` finish first, a query after it is better-sqlite3's TypeError.
  Messages with invalid UTF-8 cannot reach Python's strict decoding: the engine writes such bytes as
  `\xNN`.

## X-R9. Datalog (mdatalog, the engine's API)

Datalog is not reachable from SQL or msqld, only from `mdatalog` and `DatalogEngine`, so a
program that never ends is no server's DoS. It is the same with Soufflé.

- Differential: `tests/datalog/dldiff.py` on 600 new seeds (900000:900600), each with the
  DBSP law. 0 differ.
- Adversarial programs, each against Soufflé 2.5:

| Program | mdatalog | Soufflé |
|---|---|---|
| unstratifiable negation (`p :- q, !p; q :- p`) | refused, naming the cycle | refused |
| an aggregate over its own relation in a recursion | refused, naming it | refused |
| `1 / 0`, `5 % 0` | the tuple fails (docs/sql-engine-design.md 5.1) | SIGFPE crash |
| `2147483647 + 1`, `-2147483648 / -1` | 2147483648 (numbers are 64-bit) | 32-bit wrap |
| 100,000 nested parentheses | "the program nests deeper than 200 levels" | the preprocessor fails |
| a relation of arity 2,000 | runs | asserts, core dump |
| `range(0, 2000000000)` counted, under `ulimit -v 4G` | `writ::out_of_memory`, exit 1 after 32 s | — |
| a symbol doubled 40 times (`cat(x, x)`) | std::bad_alloc, abort | — |

- Held. The last row is the error model's rule, docs/error-model.md: out of memory
  terminates.
- No defect.

## X-R10. The whole suite under ASan

The full ctest on build/asan (2050 tests, LeakSanitizer on), after a full build.

- **Defect 15:** `numeric` input refused after its digits were read (bad syntax past them,
  an exponent out of range) leaked its digit buffer: PostgreSQL frees it with the statement's memory context, and the port had
  none. **Fix:** pg_numeric.inc frees it at both error exits.
- **Defect 16:** an OLTP read context opened while the writer committed leaked snapshot
  descriptors (16 to 23 kB a run of the test, "Zero refcounter for attached snapshot
  descriptor"). The file's header named a consistency point other than the published one
  (the writer's next, not yet published, or one rolled back), and the context attached the
  published one after it. A later follow of the first made a second descriptor of one
  snapshot: the history's map kept one, and the other was never deleted. In msqld each
  thread's context leaked so, unboundedly. **Fix:** such a context starts its history again
  at the published head (`HistoryTree::restart_at`), before any reader holds a snapshot.
- **Defect 17 (found while checking 54001 under ASan):** **a client killed msqld** with nesting
  the parser's guard did not count. That guard counts parentheses, brackets and prefix
  operators, at most 200, and the parser's recursion checks no stack (it is generated). It
  failed in three ways:
  - `CASE … END` nests without a parenthesis: 3000 of them overflowed a session fiber's
    8 MiB.
  - 199 `CASE WHEN true THEN (` were under the count. At 49 kB a level that is 9.7 MiB.
  - A chain of 20000 `UNION`s overflowed the lowering, whose recursion over set operations
    had no check.

  **Fix:**
  - The guard counts `CASE … END`, two levels each.
  - The guard compares the stack the parse needs with what is left: a level costs 32 kB
    (160 kB on a sanitizer's build), plus 96 kB (256 kB) of base.
  - Every recursion's check also stops 256 kB above the stack's real end. That end comes from
    the new `fibers::this_fiber::stack_limit()`: a fiber's stack above its guard page, or the
    thread's. A C API caller's thread of 1 MiB therefore gets 54001, not a crash.
  - `Lower::query` checks the stack.

  Measured with `ulimit -s` on msql, per level:

  | Construct | build/dev | build/asan |
  |---|---|---|
  | parenthesis | 24 kB | 111 kB |
  | subquery | 28 kB | 129 kB |
  | `CASE … (` | 49 kB | 224 kB |

  Base: about 60 kB on dev, 190 kB on ASan.

  Cost: `stack_too_deep()` now compares with one precomputed floor (the higher of top −
  MaxStackDepth and the real end). A second thread-local read cost 28 instructions a row in
  libmsql's dynamic TLS. Probe `select sum(x + 1 + x * 2) from generate_series(1, 3000000)`,
  build/release, `perf stat -e instructions:u`: 4,895.8 M before, 4,775.3 M after (−2.5%).

  Tests: `tests/unit/sql_system_review_test.cpp`, and three statements more in msqld's
  `review_q9`.
- **Defect 18:** the store tests of `swmr_misuse_test.cpp` used fixed directories in TMPDIR.
  Two test programs at once (build/dev and build/asan) shared them: "already locked", a file
  gone, a full store. **Fix:** the directories (and those of three other tests) carry the
  process id.
- **Not defects, now told to the sanitizer:**
  - The fibers test of a waiter whose scheduler is gone leaks by design (M-R20).
  - The `corrupt:` test of a branch with no children cannot release that branch's children.
  - `ram device: a growth past the memory` asks for 4 PiB. ASan now returns null, as malloc
    does (`allocator_may_return_null`).
- **Left as ASan's environment:**
  - `datascope.damaged_store` sets `ulimit -v`, and ASan cannot reserve its shadow memory under
    it.
  - Timeouts, from a slowdown of 5–20×: `inline_nqueens`, the 400,000-row stream in
    `msqld.protocol`, the MCP slow query.
  - The 100-level statements of `review_q9`, `index-between-1000-0`, `index-in-10-5` and
    pgdiff's `review_q31` exceed ASan's stack. They now end in 54001, where q9 crashed the
    parser before.
- Held: the dev suite, 2071 tests.

Then the full ctest on build/tsan.

- **Defect 19:** sessions of one memory database on threads (P0: "the others wait as
  threads") updated the database's branch bookkeeping without a lock. The bookkeeping is the
  open branches per master, the old masters to drop, and the statements since the last
  pack. TSan found two threads' statements ending at once. A lost count dropped a master
  under another session's branch, or kept it for good. **Fix:** `branches_mutex` around the
  bookkeeping. A commit's "drop now, or when the last branch on it ends" is one step under
  it (`drop_replaced`), and the pack counter is atomic.
- **Defect 20:** `InitMemoriaExplicit()` ran every registration again at each call, and
  `Database::open()` calls it. Two threads opening databases at once replaced a container
  type's reflection while the other used it: TSan saw a destroyed reflection's vptr read in
  datascope's concurrent MCP sessions. **Fix:** it and `InitMemoriaCoreExplicit()` run once
  per process (a function's static). Each open also no longer re-registers every type.
- **Defect 21 (a test's):** the M-R9 test's flag was a plain bool written by another thread.
- **Left as TSan's environment:**
  - `setrlimit` under TSan (datascope.damaged_store);
  - the tests that check a death by SIGABRT (TSan's exit is 66);
  - timeouts: `batch_ring_test`, `tests-rr.containers`, `inline_nqueens`, msqld's stream;
  - review_q9's stack, as on ASan.

## Series 9: summary

- 21 defects, fixed with tests.
- What killed or wedged the server:
  - a session blocked in a write (X-R2/3);
  - descriptors, file size and accept errors (X-R7);
  - nesting the parser's guard missed (X-R10).
- Races: a memory database's sessions on threads, and the process's init run again (X-R10).
- What leaked:
  - a thread's statement lock (X-R8);
  - a numeric's buffer, and read contexts' descriptors (X-R10).
- Gaps closed: FETCH … WITH TIES (X-R4), PostgreSQL's frame limits (X-R6), max_connections
  (X-R7).
- New stress, crash, fuzz and resource tests: `msqld.stress`, `msqld.crash`, `msqld.fuzz`,
  `msqld.resources`.
