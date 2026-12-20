#!/usr/bin/env python3
# Copyright 2026 Ralph Montague
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

# Concurrent transactions as PostgreSQL's clients expect them
# (docs/msqld-concurrency-design.md), on the OLTP store (durable, --data),
# the SWMR store and the memory store. CC1: a COMMIT never waits for
# another session's open transaction:
# - A commits while B waits for the writer; the client commits B only after
#   A's COMMIT returns (it hung: A's consistency point waited for B's end);
# - the report's cycle: A holds an advisory lock B then waits for;
# - many clients in explicit transactions at once.
# CC8: a reader's open transaction holds nothing, on every store; the memory
# store's image is written beside a reader, after a writer's end.
#
# CC2: one waits-for graph: a wait for the writer an edge to its holder, a cycle through it and an advisory
# lock 40P01 after deadlock_timeout; the failed side's writer released at
# the error (PostgreSQL's), the other goes on; pg_locks and
# pg_stat_activity show the wait.
#
#   concurrency_test.py MSQLD WORKDIR

import os
import shutil
import sys
import threading
import time

_here = os.path.dirname(os.path.abspath(__file__))
_src = open(os.path.join(_here, "cluster_test.py")).read()
_ns = {"__name__": "concurrency", "__file__": os.path.join(_here, "cluster_test.py")}
exec(compile(_src[:_src.index("\ndef main():")], "cluster_test.py", "exec"), _ns)
Server, connect, rows_of, check, failures = (_ns[k] for k in ("Server", "connect", "rows_of", "check", "failures"))
WORK = _ns["WORK"]


# Statements running, by connection: a watchdog dumps the server's threads
# once one has run for 10 s (a hang seen once, not reproduced, under ctest).
_running = {}


def watchdog(srv, stop):
    import subprocess
    while not stop.wait(1.0):
        now = time.time()
        slow = [(sql, now - t) for (t, sql) in list(_running.values()) if now - t > 10]
        if not slow:
            continue
        if not shutil.which("gdb"):
            check(False, "a statement ran for over 10 s: %r" % (slow,))
            return
        out = subprocess.run(["gdb", "-p", str(srv.p.pid), "-batch", "-ex", "thread apply all bt 40"],
                             capture_output=True, text=True, timeout=120).stdout
        sys.stderr.write("SLOW %r\n%s\n" % (slow, out))
        # Nothing here takes 10 s: a stall is a failure, its stacks above.
        check(False, "a statement ran for over 10 s: %r" % (slow,))
        return


def Q(c, sql):
    """The rows, or ('ERR', SQLSTATE, message); a hang is ('HANG',)."""
    k = (id(c), threading.get_ident())
    _running[k] = (time.time(), sql)
    try:
        res, err = c.query(sql)
    except TimeoutError:
        return ("HANG",)
    finally:
        _running.pop(k, None)
    if err:
        return ("ERR", err.fields.get("C"), err.fields.get("M"))
    return rows_of(res)


def Qd(c, sql):
    """As Q, an error's DETAIL too."""
    try:
        res, err = c.query(sql)
    except TimeoutError:
        return ("HANG",)
    if err:
        return ("ERR", err.fields.get("C"), err.fields.get("M"), err.fields.get("D"))
    return rows_of(res)


def timed(c, sql):
    t0 = time.time()
    r = Q(c, sql)
    return r, time.time() - t0


def commit_then_waiting_writer(port, what):
    a = connect(port, "postgres")
    b = connect(port, "postgres")
    Q(a, "DROP TABLE IF EXISTS t1")
    check(Q(a, "CREATE TABLE t1(id int PRIMARY KEY, v int)") == [], what + ": CREATE TABLE")
    Q(a, "INSERT INTO t1 VALUES (1, 0)")
    for i in range(20):
        Q(a, "BEGIN")
        Q(a, "UPDATE t1 SET v = v + 1 WHERE id = 1")
        r = {}
        th = threading.Thread(target=lambda: r.setdefault("b", Q(b, "BEGIN; UPDATE t1 SET v = v + 10 WHERE id = 1")))
        th.start()
        time.sleep(0.03)
        res, secs = timed(a, "COMMIT")
        check(res == [] and secs < 5, "%s: A's COMMIT while B waits for the writer, then holds it (%r, %.2fs)" % (what, res, secs))
        th.join(30)
        check(r.get("b") == [], "%s: B's UPDATE after A's COMMIT: %r" % (what, r.get("b")))
        check(Q(b, "COMMIT") == [], what + ": B's COMMIT")
    check(Q(a, "SELECT v FROM t1") == [["220"]], what + ": 20 times 11 added")
    a.terminate()
    b.terminate()


def advisory_cycle(port, what):
    # The report's: A's commit waited for B's transaction, B for A's lock.
    a = connect(port, "postgres")
    b = connect(port, "postgres")
    Q(a, "DROP TABLE IF EXISTS t2")
    Q(a, "CREATE TABLE t2(id int PRIMARY KEY, v int)")
    Q(a, "INSERT INTO t2 VALUES (1, 0)")
    for i in range(5):
        check(Q(a, "SELECT pg_advisory_lock(7)") == [[""]], what + ": A takes the advisory lock")
        Q(a, "BEGIN")
        Q(a, "UPDATE t2 SET v = v + 1 WHERE id = 1")
        r = {}

        def bjob():
            r["b"] = Q(b, "BEGIN; UPDATE t2 SET v = v + 1 WHERE id = 1; SELECT pg_advisory_lock(7)")
            r["commit"] = Q(b, "COMMIT")
            r["unlock"] = Q(b, "SELECT pg_advisory_unlock(7)")
        th = threading.Thread(target=bjob)
        th.start()
        time.sleep(0.05)
        res, secs = timed(a, "COMMIT")
        check(res == [] and secs < 5, "%s: A's COMMIT, B waiting for A's lock (%r, %.2fs)" % (what, res, secs))
        check(Q(a, "SELECT pg_advisory_unlock(7)") == [["t"]], what + ": A's unlock")
        th.join(30)
        check(r.get("b") == [[""]] and r.get("commit") == [] and r.get("unlock") == [["t"]], "%s: B: %r" % (what, r))
    check(Q(a, "SELECT v FROM t2") == [["10"]], what + ": both sessions' updates")
    a.terminate()
    b.terminate()


def writer_deadlock(port, what, rounds=3):
    # A holds an advisory lock; B's transaction writes, then waits for A's
    # lock; A's write waits for B's writer: a cycle. One of them fails with
    # 40P01 after deadlock_timeout (B: its wait began first), the other goes
    # on at once (the failed transaction's writer released at its error).
    a = connect(port, "postgres")
    b = connect(port, "postgres")
    Q(a, "DROP TABLE IF EXISTS t4")
    Q(a, "CREATE TABLE t4(id int PRIMARY KEY, v int)")
    Q(a, "INSERT INTO t4 VALUES (1, 0)")
    apid = Q(a, "SELECT pg_backend_pid()")[0][0]
    bpid = Q(b, "SELECT pg_backend_pid()")[0][0]
    Q(a, "SET deadlock_timeout = '200ms'")
    Q(b, "SET deadlock_timeout = '200ms'")
    done = 0
    for i in range(rounds):
        check(Q(a, "SELECT pg_advisory_lock(9)") == [[""]], what + ": A's advisory lock")
        check(Q(b, "BEGIN") == [] and Q(b, "UPDATE t4 SET v = v + 1") == [], what + ": B writes")
        r = {}
        th = threading.Thread(target=lambda: r.setdefault("b", Qd(b, "SELECT pg_advisory_lock(9)")))
        th.start()
        time.sleep(0.05)
        res, secs = timed(a, "UPDATE t4 SET v = v + 10")
        th.join(30)
        rb = r.get("b")
        if res == []:
            # B failed: its message and DETAIL PostgreSQL's, the cycle's lines.
            check(rb is not None and rb[:3] == ("ERR", "40P01", "deadlock detected"), "%s: B's 40P01 (%r)" % (what, rb))
            detail = rb[3] if rb and len(rb) > 3 else ""
            check(("Process %s waits for" % bpid) in (detail or "") and ("blocked by process %s." % apid) in (detail or ""),
                  "%s: the cycle's DETAIL (%r)" % (what, detail))
            check(secs < 5, "%s: A's UPDATE after B's error (%.2fs)" % (what, secs))
            check(Q(b, "SELECT 1")[:2] == ("ERR", "25P02"), what + ": B's transaction aborted")
            check(Q(b, "ROLLBACK") == [], what + ": B's ROLLBACK")
            done += 10
        else:
            check(res[:2] == ("ERR", "40P01"), "%s: A's 40P01 (%r)" % (what, res))
        check(Q(a, "SELECT pg_advisory_unlock(9)") == [["t"]], what + ": A's unlock")
        if res != []:
            th.join(30)
            check(Q(b, "COMMIT") == [], what + ": B's COMMIT")
            check(Q(b, "SELECT pg_advisory_unlock(9)") == [["t"]], what + ": B's unlock")
            done += 1
    check(Q(a, "SELECT v FROM t4") == [[str(done)]], "%s: the survivors' writes (%d)" % (what, done))
    a.terminate()
    b.terminate()


def writer_wait_shown(port, what):
    # A wait for the writer as PostgreSQL's for a transaction: pg_locks'
    # transactionid rows (the holder's granted ExclusiveLock, the waiter's
    # ShareLock not granted), pg_stat_activity's wait_event_type Lock.
    a = connect(port, "postgres")
    b = connect(port, "postgres")
    c = connect(port, "postgres")
    Q(a, "DROP TABLE IF EXISTS t5")
    Q(a, "CREATE TABLE t5(id int PRIMARY KEY, v int)")
    Q(a, "INSERT INTO t5 VALUES (1, 0)")
    apid = Q(a, "SELECT pg_backend_pid()")[0][0]
    bpid = Q(b, "SELECT pg_backend_pid()")[0][0]
    Q(b, "BEGIN")
    Q(b, "UPDATE t5 SET v = 1")
    r = {}
    th = threading.Thread(target=lambda: r.setdefault("a", Q(a, "UPDATE t5 SET v = 2")))
    th.start()
    time.sleep(0.3)
    locks = Q(c, "SELECT pid, mode, granted, transactionid FROM pg_locks WHERE locktype = 'transactionid' ORDER BY granted DESC")
    check(locks == [[bpid, "ExclusiveLock", "t", bpid], [apid, "ShareLock", "f", bpid]], "%s: pg_locks (%r)" % (what, locks))
    act = Q(c, "SELECT wait_event_type FROM pg_stat_activity WHERE pid = %s" % apid)
    check(act == [["Lock"]], "%s: pg_stat_activity (%r)" % (what, act))
    blocking = Q(c, "SELECT w.pid FROM pg_locks w JOIN pg_locks h ON h.transactionid = w.transactionid AND h.granted "
                    "WHERE NOT w.granted AND h.pid = %s" % bpid)
    check(blocking == [[apid]], "%s: waiters joined to the holder (%r)" % (what, blocking))
    check(Q(b, "COMMIT") == [], what + ": B's COMMIT")
    th.join(30)
    check(r.get("a") == [], "%s: A's UPDATE (%r)" % (what, r))
    check(Q(c, "SELECT count(*) FROM pg_locks WHERE locktype = 'transactionid'") == [["0"]], what + ": no rows after")
    for x in (a, b, c):
        x.terminate()


def transaction_kinds(port, what):
    # CC7 (docs/msqld-concurrency-design.md): a plain BEGIN reads until its
    # first write, then takes the head with its catalog (another session's
    # DDL between: no 40001); READ WRITE takes the writer at the BEGIN.
    a = connect(port, "postgres")
    b = connect(port, "postgres")
    Q(a, "DROP TABLE IF EXISTS t5")
    Q(a, "CREATE TABLE t5(id int PRIMARY KEY, v int)")
    Q(a, "INSERT INTO t5 VALUES (1, 0)")
    check(Q(a, "BEGIN") == [] and Q(a, "SELECT v FROM t5") == [["0"]], what + ": a dynamic transaction reads")
    check(Q(b, "ALTER TABLE t5 ADD COLUMN w int DEFAULT 5") == [], what + ": another session's ALTER TABLE")
    check(Q(b, "CREATE TABLE t5b(x int)") == [], what + ": another session's CREATE TABLE")
    r = Q(a, "INSERT INTO t5 VALUES (2, 1)")
    check(r == [], "%s: the first write after another's DDL: %r" % (what, r))
    r = Q(a, "SELECT id, w FROM t5 ORDER BY id")
    check(r == [["1", "5"], ["2", "5"]], "%s: the head's catalog read after the first write: %r" % (what, r))
    check(Q(a, "INSERT INTO t5b VALUES (1)") == [] and Q(a, "COMMIT") == [], what + ": the dynamic transaction committed")
    Q(b, "DROP TABLE t5b")

    # READ WRITE: the writer from the BEGIN; another's write waits, its reads go on.
    check(Q(a, "BEGIN READ WRITE") == [] and Q(a, "SELECT v FROM t5 WHERE id = 1") == [["0"]], what + ": BEGIN READ WRITE")
    Q(b, "SET lock_timeout = '200ms'")
    r = Q(b, "UPDATE t5 SET v = 9 WHERE id = 1")
    check(r[0] == "ERR" and r[1] == "55P03", "%s: another's write waits for the READ WRITE transaction: %r" % (what, r))
    check(Q(b, "SELECT count(*) FROM t5") == [["2"]], what + ": another's read goes on")
    check(Q(a, "UPDATE t5 SET v = v + 1 WHERE id = 1") == [] and Q(a, "COMMIT") == [], what + ": READ WRITE committed")

    # A BEGIN READ WRITE that could not take the writer begins nothing.
    check(Q(b, "BEGIN") == [] and Q(b, "UPDATE t5 SET v = v + 1 WHERE id = 1") == [], what + ": B holds the writer")
    Q(a, "SET lock_timeout = '200ms'")
    r = Q(a, "BEGIN READ WRITE")
    check(r[0] == "ERR" and r[1] == "55P03", "%s: BEGIN READ WRITE times out: %r" % (what, r))
    Q(a, "BEGIN")
    check(not a.notices, "%s: no transaction after the failed BEGIN READ WRITE: %r" % (what, a.notices))
    Q(a, "ROLLBACK")
    check(Q(b, "COMMIT") == [], what + ": B committed")
    Q(a, "RESET lock_timeout")
    Q(b, "RESET lock_timeout")
    check(Q(a, "SELECT v FROM t5 WHERE id = 1") == [["2"]], what + ": both increments")

    # READ ONLY: a reader to the end.
    Q(a, "BEGIN READ ONLY")
    r = Q(a, "INSERT INTO t5 VALUES (3, 0)")
    check(r[0] == "ERR" and r[1] == "25006", "%s: READ ONLY refuses a write: %r" % (what, r))
    Q(a, "ROLLBACK")
    a.terminate()
    b.terminate()


def readers_do_not_wait(port, what, db_file=None):
    # CC8 (docs/msqld-concurrency-design.md): a reader's open transaction
    # holds nothing; another session's BEGIN, write, DDL and commit go on at
    # once, the reader keeps its snapshot. On the memory store its image is
    # written while a reader is open, not while a writer is (an active
    # snapshot): after the writer's end.
    a = connect(port, "postgres")
    b = connect(port, "postgres")
    Q(a, "DROP TABLE IF EXISTS t6")
    Q(a, "DROP TABLE IF EXISTS t6b")
    Q(a, "CREATE TABLE t6(id int PRIMARY KEY)")
    Q(a, "INSERT INTO t6 VALUES (1), (2)")
    Q(b, "SET lock_timeout = '1s'")
    check(Q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ") == [] and Q(a, "SELECT count(*) FROM t6") == [["2"]], what + ": a reader's snapshot")
    for sql in ("BEGIN", "INSERT INTO t6 VALUES (3)", "COMMIT", "INSERT INTO t6 VALUES (4)", "CREATE TABLE t6b(x int)",
                "SELECT count(*) FROM t6"):
        r, secs = timed(b, sql)
        check(not (isinstance(r, tuple)) and secs < 0.5, "%s: %s beside a reader's transaction: %r %.2fs" % (what, sql, r, secs))
    check(Q(a, "SELECT count(*) FROM t6") == [["2"]], what + ": the reader keeps its snapshot")
    r = Q(a, "SELECT count(*) FROM t6b")
    check(r[:2] == ("ERR", "42P01"), "%s: the reader does not see a table made after its snapshot: %r" % (what, r))
    Q(a, "ROLLBACK")
    check(Q(a, "SELECT count(*) FROM t6") == [["4"]], what + ": the commits seen after the reader's end")
    if db_file:
        # A reader open: the image written (CHECKPOINT does not wait).
        Q(a, "BEGIN ISOLATION LEVEL REPEATABLE READ")
        Q(a, "SELECT count(*) FROM t6")
        Q(b, "INSERT INTO t6 VALUES (5)")
        before = os.stat(db_file).st_mtime_ns
        r, secs = timed(b, "CHECKPOINT")
        check(r == [] and secs < 5 and os.stat(db_file).st_mtime_ns != before,
              "%s: CHECKPOINT beside a reader's transaction: %r %.2fs" % (what, r, secs))
        Q(a, "ROLLBACK")
        # A writer open: the timer's checkpoint waits for its end.
        Q(b, "INSERT INTO t6 VALUES (6)")
        Q(a, "BEGIN")
        Q(a, "INSERT INTO t6 VALUES (7)")
        before = os.stat(db_file).st_mtime_ns
        time.sleep(2.5)
        check(os.stat(db_file).st_mtime_ns == before, what + ": no image while a writer is open")
        check(Q(a, "COMMIT") == [], what + ": the writer's COMMIT")
        deadline = time.time() + 10
        while os.stat(db_file).st_mtime_ns == before and time.time() < deadline:
            time.sleep(0.1)
        check(os.stat(db_file).st_mtime_ns != before, what + ": the image written after the writer's end")
        # CHECKPOINT beside a writer: written after the writer's end.
        Q(a, "BEGIN")
        Q(a, "INSERT INTO t6 VALUES (8)")
        r = {}
        th = threading.Thread(target=lambda: r.setdefault("b", timed(b, "CHECKPOINT")))
        th.start()
        time.sleep(0.5)
        check("b" not in r, what + ": CHECKPOINT waits for the writer")
        check(Q(a, "COMMIT") == [], what + ": the writer's COMMIT")
        th.join(30)
        check(r.get("b", (None,))[0] == [], "%s: CHECKPOINT after the writer's end: %r" % (what, r.get("b")))
        Q(a, "BEGIN")
        Q(a, "INSERT INTO t6 VALUES (9)")
        res = Q(b, "CHECKPOINT")
        check(res[:2] == ("ERR", "55P03"), "%s: CHECKPOINT beside a writer, lock_timeout: %r" % (what, res))
        Q(a, "ROLLBACK")
    Q(b, "DROP TABLE t6b")
    a.terminate()
    b.terminate()


def unique_winner_seen(port, what, rounds=40):
    # fcs-jobs-races: A commits a row while B waits for the writer; B then
    # meets 23505 on the key and rolls back; B's read finds the winner's row.
    # A commit of rows lets the writer go before its group's flush, and B's
    # writer began on that head: B's end waits until it is published (a read
    # opens the published head), as PostgreSQL's waiter goes on after the
    # commit. The ROLLBACK and the read in one message, at once after the error.
    a = connect(port, "postgres")
    bs = [connect(port, "postgres") for _ in range(4)]
    Q(a, "DROP TABLE IF EXISTS t7")
    Q(a, "CREATE TABLE t7(id int PRIMARY KEY, v text)")
    misses = []
    for k in range(rounds):
        b = bs[k % len(bs)]
        Q(b, "SELECT count(*) FROM t7")
        Q(a, "BEGIN")
        Q(a, "INSERT INTO t7 VALUES (%d, 'a')" % k)
        out = {}

        def bside():
            Q(b, "BEGIN")
            out["insert"] = Q(b, "INSERT INTO t7 VALUES (%d, 'b')" % k)
            out["seen"] = Q(b, "ROLLBACK; SELECT v FROM t7 WHERE id = %d" % k)

        th = threading.Thread(target=bside)
        th.start()
        time.sleep(0.03)
        Q(a, "COMMIT")
        th.join(30)
        r = out.get("insert")
        if not (isinstance(r, tuple) and r[1] == "23505") or out.get("seen") != [["a"]]:
            misses.append((k, r, out.get("seen")))
    check(not misses, "%s: the winner's row read after a 23505 and its rollback: %r" % (what, misses[:3]))
    a.terminate()
    for b in bs:
        b.terminate()


def many_clients(port, what, n=8, rounds=25):
    # Explicit transactions of many clients at once: each waits for the
    # writer, none for another's open transaction at its COMMIT.
    a = connect(port, "postgres")
    Q(a, "DROP TABLE IF EXISTS t3")
    Q(a, "CREATE TABLE t3(id int PRIMARY KEY, v int)")
    Q(a, "INSERT INTO t3 SELECT g, 0 FROM generate_series(0, %d) g" % (n - 1))
    cs = [connect(port, "postgres") for _ in range(n)]
    errors = []
    slowest = [0.0]

    def worker(i):
        c = cs[i]
        for r in range(rounds):
            for sql in ("BEGIN", "UPDATE t3 SET v = v + 1 WHERE id = %d" % i, "SELECT v FROM t3 WHERE id = %d" % i, "COMMIT"):
                res, secs = timed(c, sql)
                if isinstance(res, tuple):
                    errors.append((i, sql, res))
                    return
                if sql == "COMMIT":
                    slowest[0] = max(slowest[0], secs)
    ths = [threading.Thread(target=worker, args=(i,)) for i in range(n)]
    for t in ths:
        t.start()
    for t in ths:
        t.join(300)
    check(not errors, "%s: many clients: %r" % (what, errors[:3]))
    check(slowest[0] < 5, "%s: the slowest COMMIT took %.2fs" % (what, slowest[0]))
    if not errors:
        check(Q(a, "SELECT sum(v) FROM t3") == [[str(n * rounds)]], what + ": every commit")
    for c in cs:
        c.terminate()
    a.terminate()


def run_store(store):
    d = os.path.join(WORK, store)
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(d)
    extra = ["--checkpoint-interval", "1"] if store == "memory" else []
    srv = Server("--data", os.path.join(d, "data"), "--store", store, "--superuser-for-unknown", *extra)
    stop = threading.Event()
    threading.Thread(target=watchdog, args=(srv, stop), daemon=True).start()
    t0 = time.time()
    try:
        commit_then_waiting_writer(srv.port, store)
        # CC8: the memory store's as the durable stores' (it ran one
        # transaction at a time before).
        advisory_cycle(srv.port, store)
        writer_wait_shown(srv.port, store)
        transaction_kinds(srv.port, store)
        unique_winner_seen(srv.port, store)
        readers_do_not_wait(srv.port, store, os.path.join(d, "data", "postgres.mdb") if store == "memory" else None)
        writer_deadlock(srv.port, store)
        many_clients(srv.port, store)
        print("%s: %.1fs" % (store, time.time() - t0))
    finally:
        stop.set()
        srv.stop()


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    for store in ("oltp", "swmr", "memory"):
        run_store(store)
    if failures:
        sys.stderr.write("%d failures\n" % len(failures))
        sys.exit(1)
    print("msqld concurrency: ok")


main()
