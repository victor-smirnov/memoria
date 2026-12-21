# Parallelism review (series 5, P-R1..P-R10)

Status: done 2026-12-13 (started 2026-12-13).

Adversarial testing of the code of docs/msqld-parallelism-design.md (P0-P7): msqld's
threads, read contexts, the catalog's versions, domains and their caches, placement,
admission, rebalancing, yields, the stop. Method as docs/sql-ctr-review.md: each
candidate confirmed by a failing test (or named as found by reading where a test cannot
reach it), fixed, the full suite and `kb check` green, a commit a round.

## P-R1: races and thread state under every mechanism (2026-12-13)

Black box first: the msqld protocol suite under TSan with `--threads 4 --rebalance true
--max-active 2 --statement-slice 100`: clean, every test passing. Then the state a yield
(P6) leaves to another statement of the thread:

1. **The regex engine's statement was the thread's** (`pgre_raw::tl_ctx`, its interrupt,
   its ticks): a match yielding at its interrupt poll let another statement's match set
   them; the first then polled the other's statement (its cancel unseen, the other's
   timeout taken), and one's end left the other's pointer behind: SIGSEGV. `StackSuspend`
   keeps them aside (`suspend_regex_state` / `resume_regex_state`). Test: two sessions'
   long matches in fibers of one thread, one cancelled, one timed out: each its own error.
2. **A match's subject was the thread's buffer** (`matches`' `thread_local` UTF-32 text):
   another statement's match overwrote it while the first was suspended, so the first
   matched the other's text. A match uses the buffer only when no other match of the
   thread holds it. Test: a suspended primality match beside another session matching
   other texts gives its own answers (mutation: the shared buffer gives "f" for 3003).
3. **A regex evicted from the thread's cache was freed under a suspended match** (found
   by reading; the cache holds 32): compiled regexes are shared, a match keeps its own.
   The same test compiles 40 patterns a statement beside the match.
4. **A statement waiting for a place (P5c) ignored CancelRequest and the stop**: it waited
   for its turn, up to the writer's holder's `lock_timeout`. A cancel (or the stop) ends
   the wait; the statement starts beyond the cap and fails at once with 57014 (57P01),
   its ticket skipped when reached. Test: `--max-active 1`, the queued SELECT cancelled
   while the placed INSERT waits for the writer: 57014 within 2 s (was none in 5 s).
5. **Not a bug, a stall:** a read of another thread waiting while the writer committed a
   change of the catalog (`catalog_changing`, its flush included) spun the thread with
   `std::this_thread::yield()`, every session of the thread stalled; it now yields to
   the thread's fibers inside a `StackSuspend` (the thread's reader taken again after).

Checked and fine: `msql_set_domains` from the home thread, inside a transaction (its
change is not undone by ROLLBACK, as PostgreSQL's functions with effects outside the
transaction), concurrent changes (one at a time on the home thread).

## P-R2: session lifecycle across threads (2026-12-13)

A churn of six clients over four threads (each connection runs one of: a transaction
left open, an autocommit UPDATE, a portal suspended, COPY FROM left unfinished, a long
read, LISTEN/NOTIFY, a cancel, a read-only transaction; then its socket closes abruptly)
beside a writer looping UPDATEs; every mechanism on and off.

1. **A moved statement's head let go on another thread: abort** (`--rebalance`): every
   statement's start (`Storage::refresh`) takes a head of its thread's read context; a
   statement that failed before it opened it (42P01, 42883) left it in the session, and
   the session's end (or its next statement on its own thread) let it go there: the
   snapshot descriptor's fiber mutex was the other thread's ("primitive used from two
   schedulers"). The session's committed snapshot is now let go on the thread that read
   it, before a statement leaves for another thread and after it ran there
   (`Database::release_view`, in `Session::at`), and Storage aborts with a message when
   one is let go elsewhere (`check_head_thread`), so the mistake shows at once, not when
   the session holds the head's last reference. Test: `rebalancing()`'s moved sessions
   also read a missing table, then end; the server serves and exits 0 (without the fix:
   the check's abort).
2. **The statements of gone clients ran** (and starved the writer): an UPDATE waiting for
   the writer kept its session after its client left, and ran after the holder; with
   churn, 2244 such sessions queued, the live writer's UPDATEs waited behind them (a run
   timed out). `--client-check-interval` (above). Test: `client_gone()`: a waiting
   UPDATE's client closes; its session ends within the interval and its UPDATE does not
   run (with the check off: both fail).
3. Moves only a Query with no portal open (a portal's rows come from the thread that
   opened it).

Checked and fine: sessions and `msql_workers` counts return to the live ones after the
churn (placement's counts, admission's running/queued); NOTIFY to sessions that closed;
cancel of sessions that closed; COPY FROM cut off.

## P-R3: the catalog and the head under DDL (2026-12-13)

A writer looping `DROP TABLE e; CREATE TABLE e AS ...`, `ALTER TABLE d ADD COLUMN` with a
marker updated in the same transaction, and REINDEX, beside readers on the other threads
(simple queries and prepared statements, re-prepared at 0A000) that check a row's columns
against its marker and a table's rows against its version.

1. **A plan run on a later catalog's head: "Container ... is not found" (XX000).** A
   statement's run took the catalog twice: `execute_statement` (`Storage::refresh`, the
   plan bound again when it changed) and then `Storage::begin_statement`, whose refresh
   took the head with the catalog committed meanwhile. A read on another thread whose
   pair changed between the two ran the plan bound to the older catalog on the newer
   head: the table it named dropped there (a write on the home thread waiting for the
   writer met the same, unseen: DML resolves its table again at the run). The run binds
   again when the statement's start changed the catalog's version. Found by diagnostics
   that ruled out the store first: the published head and the catalog it was paired with
   agreed (a fresh read context on a plain thread found the container right after the
   commit and before the next one); the statement's plan was older. Test:
   `ddl_beside_reads()`: 3 s of DROP/CREATE beside 8 readers (without the fix it failed in
   4 runs of 4, under a second each), then column counts against the marker.
2. Checked and not a bug: `follow_consistency_point` takes a head as the one it follows
   when its superblock's position is the same. A later point's superblock cannot be at
   that position: an idle context announces its head (its store's history head is in
   use), so the writer does not give that superblock back (a test committing 2000 points
   in a 16 MiB file never put one there).

Checked and fine: the publication order (`catalog_changing` set before the commit, the
head published inside it, the catalog after, the flag cleared last; a reader's pair
retried on any change, its catalog held so a pointer is not reused); the domain caches
under DDL (dropped at the free, before a reuse); prepared statements re-planned after
ALTER (0A000 for a fixed result shape, as PostgreSQL's).

## P-R4: domains under load; long writes (2026-12-13)

`msql_set_domains` churned (numa, l3, halves, one core a domain, one core; at times inside a
transaction) beside readers over every thread checking rows and a writer updating the
table whole: every read right, every change made, the caches used. One change took 0.9 s
(up to 3.7 s): it waits for each thread in turn, and the home thread ran the writer's
UPDATE, which never let it go.

1. **A long write polled nowhere** (P6 covered reads): UPDATE, DELETE, INSERT ... SELECT,
   COPY FROM and ON CONFLICT ran their rows without `poll_interrupt`, so
   `statement_timeout` and a cancel were seen only at their end (an UPDATE of 20000 rows
   with a 50 ms timeout ran its 0.27 s and succeeded), and their thread's other sessions
   waited for them (a session of the home thread beside a looping UPDATE: 80 ms a
   statement). The write loops poll now, and the table's read before them.
2. **A write polled at a read's pace would still keep its thread**: at 1024 rows a poll, an
   UPDATE's 13 us rows ran 13 ms between two (the slice is looked at only there). A write
   polls every 32 rows. The session of the home thread beside the UPDATE: 0.8 ms a
   statement; one of another thread whose transaction hops home: 4 ms (from 90).
   Costs: docs/sql-interrupt.md (-2.3% instructions: batches of 1024 rows).
   Test: "sql: a long write is interrupted and yields (P-R4)": statement_timeout ends
   UPDATE, DELETE and INSERT ... SELECT leaving nothing; five point reads end while a
   100000-row UPDATE runs (without the fix: no timeout, no read before its end).

Open: a hop to a busy home thread still costs a few ms (its reactor sees the message at its
next poll of the queues).

## P-R5: admission (2026-12-13)

A churn of 16 clients under `--max-active 1` (4 threads) and `--max-active 2` (2 threads,
100 us slices), on the OLTP store and in memory: statements ended by statement_timeout, by
CancelRequest while queued or running, by their client's disconnect; transactions with an
error, left open by a disconnect; portals run in parts; failing statements; point reads.
After 12000 operations no place or ticket was left (msql_workers: running 1, the query
itself; queued 0), a read ran at once; SIGTERM with 20 statements queued ended in 0.2 s.
A write waiting for the writer holds no place (writes run at home, admitted nowhere), so a
transaction left open does not stop its thread's reads (checked: a read beside an UPDATE
waiting for the writer, `--max-active 1`, ran at once). No defect found; the queued cancel
and stop were P-R1's.

## P-R6: yields (2026-12-13)

With writes yielding too (P-R4), what a yield lets run beside a statement:
- the thread's state kept aside by `StackSuspend` (the session scope, extra_float_digits,
  the regex engine's since P-R1); the other thread locals are a test switch (numeric's
  fast paths) and the parser's (identifier truncations, never across a poll);
- a memory store server's checkpoint (1 s) beside looping UPDATEs that yield, readers
  checking the sum: none inconsistent; SIGTERM and `kill -9` reopen at a whole update
  (the checkpoint skips while a session holds the database);
- DROP TABLE and five tables made and dropped in its space while a scan of it yields (one
  thread and four): its count and sum the table's;
- six COPY FROM of 200000 rows at once, two cancelled and one timed out mid-stream: the
  others whole, the interrupted ones nothing (57014);
- a portal suspended between Executes while the table is updated, rows deleted, the table
  dropped: it reads its snapshot whole (one thread and four);
- the protocol suite under TSan with `--threads 4 --rebalance true --max-active 2
  --statement-slice 100`: every test passing, no report.
No defect found.

## P-R7: moved reads (2026-12-13)

`--rebalance true`, one thread loaded by seven sessions' long reads until a session's reads
ran elsewhere (the home thread, the idlest): a moved read cancelled by CancelRequest
(57014); a NOTIFY to a listener of the loaded thread delivered; a moved read whose client
left ended with its session (`--client-check-interval`); SIGTERM while moved reads ran:
exit 0 in 0.26 s. The session's away fibers end synchronously (`end_home`, `run_at_v`
waits), before the session is freed. A moved read's error leaving its head was P-R2's.
No defect found.

## P-R8: crashes with threads (2026-12-13)

`kill -9` at a random moment (0.5-3 s) of 12 clients over 4 threads, transfers between 100
accounts in transactions and autocommit inserts each remembering its acknowledged ids;
then a writer making and dropping tables (catalog commits, consistency points), with
100 us slices. Reopened: the accounts' sum whole, every acknowledged insert there, none
not attempted, every table of the catalog readable with its rows, a write accepted. 8
crashes each on /dev/shm, with and without DDL, and 4 on the 970 Pro (ext4). No
defect found.

## P-R9: NOTIFY, activity, cancel across threads (2026-12-13)

Eight listeners over 4 threads (two a channel), six senders (autocommit NOTIFY, NOTIFY
committed in a transaction, NOTIFY rolled back), four chaos clients (CancelRequest of a
running statement, pg_stat_activity, LISTEN + NOTIFY left in a transaction by a closed
connection); 15 s, with and without `--rebalance` and 100 us slices: each listener got
every committed notification of its channel once, none rolled back, in each sender's
order (110000 a run). No defect found.

PostgreSQL gaps met: `pg_sleep` (a transaction calling it was aborted, its COMMIT a
ROLLBACK, as PostgreSQL's), `pg_cancel_backend` and `pg_terminate_backend` (a cancel only
by CancelRequest). P-R10 takes them.

## P-R10: open items (2026-12-13)

P-R9's PostgreSQL gaps, made (PostgreSQL 18's texts):
- `pg_sleep(float8)`: a wait that lets the thread's other fibers run (the statement state
  kept aside, `StackSuspend`), the interrupt polled every 10 ms: a cancel and
  statement_timeout end it; no positive time (NULL, negative, NaN) no wait.
- `pg_cancel_backend(pid)`, `pg_terminate_backend(pid[, timeout])`: through the server's
  hook (`ServerHooks::signal`) on the session's thread. A cancel is CancelRequest's
  without the key; a terminate is the stop's goodbye to one session: idle (in a
  transaction too, rolled back) the FATAL 57P01 at once, running or waiting for the
  writer its statement cancelled and the FATAL in its place. With a timeout it waits for
  the session to leave the registry (false and a WARNING when it does not). The session's
  own pid: its statement's error (57014; 57P01, which msqld makes the FATAL). No session
  of the pid: false and the WARNING "PID n is not a PostgreSQL backend process". An
  embedded database's sessions all have the process's pid, so there the pid is the
  session's own.
- With the memory store a statement waits for the database as any other (one session at
  a time): a session cannot terminate the one holding it; CancelRequest still does.

Found by reading on the way:

1. **`msql_set_domains` waited for the home thread with the statement state the
   thread's** (`run_at` from a statement, P6's case without the slice): another fiber of
   the thread ran a statement meanwhile and the first resumed with its session scope. The
   wait keeps it aside (`StackSuspend`), as the new hook's does.

Tests: `sql session: pg_sleep and signals to sessions` (embedded: waits, a cancel from
another thread, statement_timeout, the session's own pid, an unknown pid's WARNING, a
negative timeout, a bad argument); msqld `backend_signals` (4 threads: a session runs
beside another's pg_sleep, pg_cancel_backend of a sleeping session, pg_terminate_backend
of a session idle, in a transaction, running, waiting for the writer and of itself, each
getting the FATAL, its transaction's and waiting INSERT's rows not kept).

The series ends. Open, as before: a hop to a busy home thread costs a few milliseconds;
P3.4b homes deferred; sequences (serial) a PostgreSQL gap.
