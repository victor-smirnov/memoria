# LISTEN / NOTIFY

Status: done, 2026-12-11 (the user: the registry of sessions in the process's memory,
"не проблема, если NOTIFY работает"). Stage SC3 of docs/sql-system-catalog-design.md.

## 1. PostgreSQL's

- **Statements.** `LISTEN channel`, `UNLISTEN channel | *`, `NOTIFY channel [, 'payload']`,
  `pg_notify(channel, payload)`. Two functions read the state: `pg_listening_channels()`
  (setof text) and `pg_notification_queue_usage()`.
- **Transactions.**
  - A NOTIFY is sent at its transaction's commit, and a rollback drops it. A ROLLBACK TO a
    savepoint drops the ones after the savepoint.
  - Within one transaction, NOTIFYs of the same channel and payload are sent once, in the
    order of their first sending.
  - LISTEN and UNLISTEN take effect at the commit.
- **Delivery.**
  - Every session listening on the channel at the sender's commit receives it, the sender
    included.
  - The message is NotificationResponse `A` (the sender's process ID, the channel, the
    payload).
  - An idle session receives it at once. A session in a transaction receives it after the
    transaction ends, before its ReadyForQuery.
- **Errors.**
  - The channel is an identifier. An empty one is 22023 "channel name cannot be empty"; one
    of 64 bytes or more is 22023 "channel name too long".
  - The payload must be under 8000 bytes, else 22023 "payload string too long".
- **DISCARD ALL** includes UNLISTEN *.

## 2. The engine's

**N-1. The registry.** An engine (one `Database`, shared by msqld's sessions) keeps a
`SessionRegistry` of its live sessions:
- each by a `SessionEntry`: its process ID, its channels, its inbox, and a wake function;
- weak references only, so a session's entry leaves when its last reference goes.

A session's entry is in its `Settings` (`Settings::session`). It is made on the first need
(embedded: the process's PID) or by `Database::set_session(pid, wake)`, which msqld calls at
a connection's start.

**N-2. The transaction's part.** The engine keeps the transaction's pending work:
- the NOTIFYs, deduplicated by (channel, payload);
- the LISTEN and UNLISTEN operations, in order;
- a mark at each savepoint.

At the end of a transaction:
- **commit:** the listen operations apply to the entry's channels, then each NOTIFY goes to
  the inbox of every registered session listening on its channel, and each such session's
  wake is called;
- **rollback:** the pending work is dropped;
- **ROLLBACK TO:** the work after the savepoint's mark is dropped.

A statement outside a transaction block ends its own transaction. LISTEN and NOTIFY write
nothing to the store.

**N-3. Reading the inbox.** `Database::take_notifications()` gives the current session's
notifications and empties its inbox.
- An embedded program calls it when it wants.
- msqld sends the inbox before each ReadyForQuery whose status is `I`.
- msqld's wake sends to an idle session (waiting for the client's bytes) at once: its
  NotificationResponses go on the committing fiber, under the session's write mutex.

**N-4. Not PostgreSQL's.**
- The registry is one engine's. Two processes on one file, or two `Database::open` of one
  file, do not notify each other.
- There is no queue of 8 GB to fill: an inbox is a session's own. A session that never
  reads its inbox keeps it in memory; `pg_notification_queue_usage()` is 0.
- msqld runs `LISTEN`, `UNLISTEN` and `NOTIFY` outside a transaction block without the
  database's lock, beside another session's write transaction (as SET). Each is its own
  transaction, delivered at once; so a Query of several NOTIFYs delivers each as it runs,
  where PostgreSQL's implicit transaction delivers them together and deduplicated.
- `pg_notify` returns text `''`: the engine has no `void` type.

## 3. Laws and tests

- A notification is delivered only after its transaction's commit. A rollback, or a ROLLBACK
  TO before it, delivers none.
- Duplicates within a transaction are delivered once, in their order.
- It is delivered to every listener on the channel at the commit, the sender included, and
  to no other session.
- LISTEN takes effect at its commit; UNLISTEN * and DISCARD ALL end every channel.
- An idle msqld session receives it without sending anything.
- The messages and their limits are PostgreSQL's.

The tests:
- tests/msqld/msqld_test.py (`notify`): sessions over the protocol;
- tests/pgdiff/inputs/notify.sql: one session's, through psql, its PID normalized;
- a unit test of the embedded API.

## 4. Progress

- 2026-12-11: the registry (`SessionEntry`, `SessionRegistry`, engine.hpp), the statements,
  `pg_notify`, `pg_listening_channels`, `pg_notification_queue_usage`, the transaction's
  pending work with savepoints, `Database::set_session` / `take_notifications`, `Settings::
  take_notifications` / `end_session`; msqld's NotificationResponse at ReadyForQuery and to
  an idle session (a write mutex per session); msql prints them as psql. Tests:
  tests/pgdiff/inputs/notify.sql (41 of 41 equal), msqld_test.py `notify`, unit "sql
  session: LISTEN and NOTIFY".
