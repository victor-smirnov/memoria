# Recent features review (series 7, A-R1..A-R15)

Status: in progress (started 2026-12-13).

Adversarial testing of the whole of Memoria, weighted to what was added last: msqld's
many databases (docs/msqld-databases-design.md), identity columns and sequences
(docs/sql-sequences-design.md), msqld's threads (docs/msqld-parallelism-design.md) and
the snapshot-state rule (docs/snapshot-state-review.md). Method as
docs/sql-ctr-review.md: each candidate confirmed by a failing test or a reproduction
(or named as found by reading), fixed, the full suite and `kb check` green, a commit a
round.

## A-R1: many databases under concurrent DDL (2026-12-13)

Three sessions ran CREATE, DROP (FORCE), RENAME and TEMPLATE over four names while six
connected to them, wrote and read, msqld on four threads (a script, then
tests/msqld/msqld_test.py `review_a1`).

1. **A thread's read context of one store dangled when another's was opened** (abort:
   a null IOLTPReadContext). `thread_readers` was a vector of the thread's contexts; a
   session took a reference to its entry and opened the head, which suspends its fiber;
   another session of the thread opened a reader of another database's store, the
   vector grew, the reference dangled. One store a thread never grew it after the first
   statement; many databases did. Now each entry is its own allocation, held by its
   user; the release loop walks a copy (a release may suspend too).
2. **54001 "stack depth limit exceeded" for plain statements.** The server called
   `Database::set_database_oid`, `copy_to` and `close` outside a statement: the
   `StackSuspend` inside them (a wait for the writer, a flush) was unanchored, and its
   end put back the thread's stack top of the moment it began, over the one of another
   session's statement that ran meanwhile. These and `checkpoint` now anchor (a server's
   call is one of the thread's statements).
3. **msqld aborted at a cross-thread wake** ("primitive used from two schedulers"). A
   database's transaction lock was the main thread's when there was one database; a
   database's home is now any thread, and a cancel (on the session's thread) and the stop
   (on the main one) woke its waiters from there. Now woken on the home thread
   (`Server::wake`); never with the OLTP store (nothing waits for its lock).
4. **Stores closed before other threads' readers of them** ("Zero refcounter for
   attached snapshot descriptor" at the stop): `close_all` closed each database on its
   home while another thread's read context still held its head. It now lets them go as
   DROP does (`unhost`).
5. **A startup's database and user names were not cut** to 63 bytes, as PostgreSQL's
   ProcessStartupPacket cuts them: a database whose name the lexer cut at its CREATE was
   not found by the name written at a connection (3D000).
6. Held: names as files (any identifier, `..`, `/`, `%`, a space, 63 bytes of UTF-8:
   at most 189 bytes of file name), a name a CREATE or RENAME is making refused to
   another, a dropped database refused at once to a new connection.

## A-R2: databases in memory stores; the stop against DDL (2026-12-13)

1. **A memory store's session ran its statements off its database's home** (abort:
   the transaction lock's fiber mutex used from two schedulers). With one database
   msqld placed every session of a memory store on its home; with many a session is
   placed before its database is known, and `runs_here()` took a memory store's session
   with no transaction for a portable one. Now only an OLTP store's session reads on
   its own thread; a memory store's session is also made and ended on the home thread
   (its store's shared state is that thread's).
2. **A CREATE, DROP or RENAME could run past the stop's close of the databases** (by
   reading: a hook's fiber on the main thread, the stop's `close_all` beside it; a
   database made after was never closed). `close_all` now takes the DDL lock (one in
   progress ends first) and DDL after the stop began is 57P01.
3. **A checkpoint's database could be let go under it** (by reading): the tick's
   checkpoint of a memory store waited at the statement lock while a DROP's close held
   it, then called through the reference the DROP had reset. It keeps its own.
4. Held: a memory database's TEMPLATE copy (the store's image), a checkpoint each on
   its home, a RENAME and a DROP with unwritten commits (written at the close: the
   renamed one's survive kill -9), SIGTERM during three TEMPLATE copies.
5. Noted for A-R15: a new OLTP database's file takes 64 MiB at once (postgres.mdb on
   /dev/shm: 64 MiB resident); a server of many small databases pays it each.
   Test: tests/msqld/msqld_test.py `review_a2`.

## A-R3: identity columns (2026-12-13)

No defect found. Held, against PostgreSQL 18 (tests/pgdiff/inputs/identity_review.sql,
56 + 22 units): DEFAULT VALUES, ON CONFLICT with `SET a = excluded.a` / `DEFAULT` /
DO NOTHING (a value consumed for every row proposed), UPDATE to DEFAULT, a column list in
any order and a column twice, SET / DROP DEFAULT refused on an identity, two identity
columns in a table, setval and ALTER SEQUENCE of an identity's sequence, OWNED BY NONE and
DROP SEQUENCE refused, int4's last values, a temporary table's identity, CREATE TABLE AS
and a view (values without identity), DROP IDENTITY then ADD again, SET GENERATED ALWAYS,
information_schema's columns, lastval, INSERT ... SELECT from the table itself, a prepared
INSERT across RESTART, SET INCREMENT, DROP IDENTITY and ADD (the plan follows each).
Under load: an identity and a serial written by 32 clients on 8 threads with rolled back
transactions between, OLTP and memory stores, kill -9 and the next values after the
restart: every value once, none given again (msqld_test.py `review_a3`); a database's
TEMPLATE copy takes its sequences' states, and the copy and the source go on apart.

Known differences, listed in expected/identity_review.sql.diffs: an INSERT's column list
has no positions (no LINE in its errors); a rolled back transaction's identity value is
given again (sequences are transactional here, docs/sql-sequences-design.md). Not here:
`UPDATE ... SET (a, b) =`, `UPDATE ... FROM` (F29), `ALTER COLUMN SET / DROP NOT NULL`
and `TYPE` (F27).

## A-R4: sessions of many databases: notifications, activity, cancel (2026-12-13)

No defect found. Held, on four threads: a channel's notifications stay in their
database (12 senders over 4 databases with one channel name, a transaction's duplicates
folded, a rolled back transaction's dropped, each sender's order kept: 3 runs);
pg_stat_activity shows every database's sessions; a session of one database cancels
(57014) and terminates another database's; DROP without FORCE names the other sessions,
with FORCE ends them. Under 8 s of a database's CREATE / RENAME / DROP FORCE loop, 8
users connecting to it and writing an identity table, LISTEN / NOTIFY, and 2 sessions
terminating and cancelling random pids of it while reading pg_stat_activity joined to
pg_database: only 3D000, 55006 (RENAME with sessions) and 57014, stderr empty, the files
equal to the databases (3 runs). Test: msqld_test.py `review_a4`.

Noted for A-R15: there is no `pg_stat_database` (monitoring tools read its
`numbackends` and counters).

## A-R5: startup packets (2026-12-13)

1. **A startup's names and values were not checked as text**: a user's name of invalid
   UTF-8 was taken, and reached the catalog as a table's owner (in the snapshot),
   `current_user` and every session's `pg_stat_activity`; a database's name of invalid
   bytes came back in the 3D000 message. Now every parameter's name and value is
   checked (22021, FATAL), except `application_name`'s value, whose bytes are kept as
   `\xNN` (PostgreSQL's).
2. **A parameter given twice was its first value**; PostgreSQL's is the last.
3. **CREATE ... TEMPLATE, DROP and RENAME refused at once a database with other
   sessions**; PostgreSQL's CountOtherDBBackends gives them 5 s to end (a client's
   sessions just closed had not yet left: `review_a2` failed once so).
4. Held: lengths 0, 4, 7, 10001, 2^31-1; no terminator; a dangling key; protocols 2.0,
   3.9 (NegotiateProtocolVersion), 4.0, unknown codes; CancelRequest short, long, bogus;
   SSLRequest followed by bytes, twice; GSSENCRequest twice; `options` with a bad
   value and a bare `-c`; `replication`; unknown and `_pq_.` parameters; bad
   client_encoding / DateStyle; `../postgres`; 300-byte names; 400 mutated and 200 cut
   startups: the server serves on, stderr empty. Test: msqld_test.py `review_a5`.

## A-R6: msql's \c and \l against a server of many databases (2026-12-13)

1. **`\c NAME` with a `.` in the name opened a file** of that name in the working
   directory (and made it), connected to a server: `\c a.b` for the database "a.b". A
   word now names a database of the server unless it is a connection string or has a
   `/` (a file then is `./name`).
2. **`\c`'s words were not psql's**: `"My DB"` was the two words `"My` and `DB"`, the
   quotes kept (a file `"My` made). They are now OT_SQLIDHACK's: `'...'` and `"..."`
   parts (`''` / `""` a quote), the quotes dropped, the case kept.
3. **`\c` with no word and `\c -` on an embedded connection** went to memory and to a
   file named `-`; both are now the current target again (psql's), `\c ''` is memory
   (tests/msql/meta.msql changed so).
4. **Short options together** (`-At`, `-tAc SQL`, `-qAtF,`) were unknown options; they are
   split as getopt's.
5. Held: `\l` with names of a `.`, a space, a quote, UTF-8; a name not there keeps the
   connection (stderr); `\c - other`, `\c - - - 1` (refused, kept), URIs and conninfo
   strings. Test: msql_remote_test.py (names as psql reads them; nothing made in the
   working directory).

## A-R7: many databases on many threads: placement, space, memory (2026-12-13)

1. **A new OLTP database's file took 64 MiB at once** (31 empty databases: 2.0 GiB on
   /dev/shm, `posix_fallocate`'s space on a disk). It now starts at 4 MiB and grows as
   its data needs (the store's growth, docs/swmr-file-growth-design.md). Measured on
   the 970 Pro's ext4, 4 threads: 300k rows of 100 bytes in 0.71 s either way (the file 64 MiB
   against 54 MiB after it), random upserts by 16 clients 2740 against 2776 tps.
2. Held: databases' homes spread over the threads (8 databases, 8 threads: writes by 4
   clients each sum to 36.5k tps against 9.2k for one database by 32 clients; reads 131k
   either way); the process's memory 75 MB empty, 88 MB with 30 databases open, 94 MB
   with a table in each (about 0.4 MB a database).
3. **Open (design, for A-R15)**: the caches' bounds are a store's: a writer's 256 MiB,
   a domain's 512 MiB and a thread's 32 MiB for each database, so a server's bound grows
   with its databases (30 busy databases: up to 30 x 768 MiB + threads'). A server-wide
   budget (PostgreSQL's one shared_buffers) needs a design: one pool the stores share,
   or bounds divided among the hosted stores.

## A-R8: a TEMPLATE copy while the template is written (2026-12-13)

No defect found. A session may join the template after CREATE's check of its sessions
and write it during the copy (PostgreSQL's too). Held, OLTP and memory stores, 4
threads: 8 writers of transfers (two updates) and an identity's rows joining 10-30 ms
after the CREATE of a copy of 200k and 600k rows (a copy 0.26-0.32 s; 69 commits in the
source during the first): each copy is one committed state (the transfers' sum 0, the
identity's rows equal to its last value), goes on apart from the source (its identity
continues from its own last value) and survives a restart; a copy issued while writers
are connected waits for them (A-R5) and takes the state they left. A session copying its
own database leaves its temporary tables, sequence values (currval), cursors and LISTENs
out. Test: msqld_test.py `review_a8` (both stores).

## A-R9: clients' views of a server's databases (2026-12-13)

1. **psql's `\l+` failed** (no `pg_tablespace`, no `pg_database_size`, no `pg_has_role`)
   and `\db` (no `pg_tablespace_location`). Added: `pg_tablespace` with PostgreSQL's
   two (pg_default 1663, pg_global 1664); `pg_database_size(name | oid)` (its file's
   bytes, 0 in memory; a name not there 3D000, an OID not there NULL);
   `pg_has_role(...)` and `has_tablespace_privilege` / `has_sequence_privilege` (true:
   one user, a superuser); `pg_tablespace_location` (''). `\l+` shows each database's
   size and tablespace.
2. Held: psql's `\l`, `\l NAME`, `\c` (names with a `.`), `\c -reuse-previous=on
   dbname=...`, `\conninfo`, `psql -l`; pgjdbc's metadata (MetadataDump.java) against a
   server of three databases equal to its dump against one (getCatalogs has the
   connection's).
3. Not here: `\db+` (`pg_tablespace_size`), `pg_database.datfrozenxid` / `datminmxid`
   (no `xid` type), `COMMENT ON DATABASE` (F35). Test: msql_remote_test.py (psql's
   `\l+` and `\db`).

## A-R10: a random life of a server's databases (2026-12-13)

1. **A CREATE DATABASE cut short by a crash left its `NAME.mdb.new` for good** (kill -9
   at random moments of a CREATE / TEMPLATE / DROP / RENAME loop: 1-2 such files in
   most of 15 restarts, a TEMPLATE copy's 30+ MiB each). They were not served (as the
   design said), but nothing removed them. The start now removes them, noting each on
   stderr.
2. **A TEMPLATE copy that failed left its `.mdb.new` too**: `copy_to`'s error returned
   before the cleanup that a failed open or rename had. It is now inside it.
3. Held: 30 seeds of a model of 120 steps (CREATE, DROP, RENAME and TEMPLATE of names
   with a `.` and a space, transactions committed and rolled back over a key-value
   table, checks, restarts by SIGTERM and by kill -9 of an OLTP server, 1-4 threads):
   the databases, their rows and the directory's files are the model's at every check
   and at the end; on memory stores (SIGTERM only) 6 seeds. Under kill -9 during DDL
   (15 restarts x 3 seeds) the served databases are the `.mdb` files, each opens.
   Test: msqld_test.py `review_a10` (a seed for each store, and a left file).

## A-R12: sequences across databases and threads (2026-12-13)

No defect found. Held, on four threads: a sequence of one name in two databases,
nextval by 16 clients in each at once (5618 and 5361 values): each database's values
once each and without gaps, its last_value their count; CACHE 10 (transactional here:
the next value follows the last given, no cache's jump), MAXVALUE 3 CYCLE (1, 2, 3, 1),
the values after a restart; a TEMPLATE copy takes the sequences' states (A-R3). OLTP
stores have no savepoints (P0): SAVEPOINT is refused with its reason and the
transaction fails, as designed.

Measured, 16 clients, 4 threads (a build beside them): `SELECT nextval` 2184 tps,
`INSERT ... VALUES (1)` 2187, `INSERT ... VALUES (nextval(...))` 2112: a sequence costs
what a write costs. An explicit `BEGIN; nextval; COMMIT` 536 tps and `BEGIN; INSERT;
COMMIT` 581: the writer is a transaction's from its first write to its COMMIT, across
the client's round trips (the single writer's price, not the sequences').
Test: msqld_test.py `review_a12`.

## A-R13: cancel, terminate, yields and domains across many databases (2026-12-13)

No defect found. Held, OLTP and memory stores, 4 threads, `--rebalance 1`,
`--statement-slice 200`: 10 sessions over 3 databases running scans, joins, updates and
pg_sleep, while a session cancels or terminates random active pids (376 cancels in 12
s), another changes the domains (`msql_set_domains`: numa, l3, explicit sets) and reads
msql_workers, and another copies a database by TEMPLATE and drops it WITH (FORCE):
only 57014, 57P01, 55006 and 42P04, the server serves on, stderr empty.
Test: msqld_test.py `review_a13` (both stores, 5 s each).

## A-R11: msqld of many databases under ASan and TSan (2026-12-13)

No defect found. build/asan and build/tsan (RelWithDebInfo) msqld: the DDL-and-sessions
stress of A-R1 (OLTP and memory stores, 15 s), the cancel / terminate / domains stress
of A-R13 (both stores, 12 s), the NOTIFY stress of A-R4, the lifecycle model of A-R10
(3 seeds), and the whole msqld_test.py with `--threads 4` (every review of this
series): no AddressSanitizer or ThreadSanitizer report, every check held. LeakSanitizer
reports 32 bytes a thread: the thread's statement lock, made once for the thread's life
on purpose (storage.cpp, `the_statement_lock`).

## A-R14: the state of the recent features is the snapshot's (2026-12-13)

The rule (2026-12-13): a database's mutable state is its snapshot's; outside it only
caches flushed before a commit. Audited: a database's OID is the snapshot's (`datoid`);
its name is its file's (the directory is the server's catalog, D1); identity columns
and sequences are the catalog's (transactional); the stateful database options are
refused (no per-database settings); `Hosted`'s fields (home, the lock, `dirty`,
`pids`, `closed`) are the process's; msql_set_domains is the server's.

1. **A memory store's OID reassigned at the start waited for the first checkpoint**: a
   file copied in (the OID of another) got a new OID by a statement, written at the
   next checkpoint; a kill -9 before it gave it again at every start (the note on
   stderr each time; the OID could differ if the databases changed). The start now
   checkpoints the database after it. OLTP stores were right (the statement commits).
   Test: msqld_test.py `review_a14`.

## A-R15: open items; series 7 done (2026-12-13)

1. **`pg_stat_database`** (A-R4) added: a row per database (and PostgreSQL's datid 0 row)
   with its sessions in `numbackends`; the cumulative counters (xact_commit, blks_hit,
   tup_*, ...) are NULL: the engine keeps no such statistics. Its double precision
   columns (blk_read_time, session_time, ...) are not there.
2. **The caches' bounds per store** (A-R7): a design, docs/msqld-cache-budget-design.md
   (draft; recommended: one `--cache-budget` divided among the hosted stores by their
   misses, each store's caches its own), waits for the user.
3. Left open, small: an INSERT's column list has no positions (A-R3); `\db+`'s
   `pg_tablespace_size`, `datfrozenxid` (A-R9); a bare `-c` in a startup's `options` is
   ignored where PostgreSQL refuses it (A-R5); `random()` (F31; met in A-R8's pgbench
   script).

### Series 7 in sum

15 rounds over the recent features (msqld's many databases, identity columns,
sequences, the parallel server): 20 defects fixed (A-R1 5, A-R2 3, A-R5 3, A-R6 4, A-R7
1, A-R9 1, A-R10 2, A-R14 1) and pg_stat_database added; rounds A-R3, A-R4, A-R8, A-R11,
A-R12, A-R13 held without one. Every round's test is in tests/msqld/msqld_test.py
(`review_a1` ... `review_a14`), msql_remote_test.py and tests/pgdiff/inputs/identity_review.sql.
