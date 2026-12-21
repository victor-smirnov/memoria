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

# Sessions' stores in msqld (docs/session-store-design.md, SS-L1, SS-L5):
# a file a session in --temp-dir, gone at the session's end; after SIGKILL
# the restart removes them; with strace and msql here, no fdatasync, fsync
# or RWF_DSYNC write on a session's file.
#
#   session_store_test.py MSQLD WORKDIR [MSQL]

import glob
import os
import shutil
import signal
import subprocess
import sys
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
MSQL = sys.argv[3] if len(sys.argv) > 3 else None

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_session_store_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of = _ns["Client"], _ns["rows_of"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
DATA = os.path.join(WORK, "data")
TMP = os.path.join(WORK, "tmp")
TRACE = os.path.join(WORK, "trace")
STRACE = shutil.which("strace")
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print("FAILED: " + what, flush=True)


def files():
    return sorted(glob.glob(os.path.join(TMP, "msql-session-*.mma")))


def wait_for(cond, seconds=5.0):
    end = time.time() + seconds
    while time.time() < end:
        if cond():
            return True
        time.sleep(0.05)
    return cond()


class Server:
    def __init__(self, prefix=(), args=()):
        cmd = list(prefix) + [MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--data", DATA, "--temp-dir", TMP] + list(args)
        self.p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True)
        self.port = int(self.p.stdout.readline().split("127.0.0.1:")[1].split(",")[0])

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        self.p.wait(timeout=60)

    def kill(self):
        # Under strace the server is strace's child: killed first (killing
        # strace alone detaches it, and it lived on).
        children = self.children()
        for child in children:
            try:
                os.kill(child, signal.SIGKILL)
            except ProcessLookupError:
                pass
        self.p.send_signal(signal.SIGKILL)
        self.p.wait(timeout=60)
        # Gone (its file lock let go) before the next server opens the data.
        check(wait_for(lambda: not any(os.path.exists("/proc/%d" % c) for c in children), 60),
              "the traced server ended")

    def children(self):
        try:
            with open("/proc/%d/task/%d/children" % (self.p.pid, self.p.pid)) as f:
                return [int(x) for x in f.read().split()]
        except OSError:
            return []


def client(port):
    return Client(port, user="postgres", params={"database": "postgres"})


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql[:60], err and err.fields))
    return rows_of(res)


# SS-L1: a file a session, made at its first temporary relation, gone at its end.
s = Server()
a, b = client(s.port), client(s.port)
q(a, "CREATE TABLE d(k int)")
check(files() == [], "no file before a temporary relation: %s" % files())
q(a, "CREATE TEMP TABLE t(k int)")
q(b, "CREATE TEMP TABLE t(k int)")
check(len(files()) == 2, "a file a session: %s" % files())
q(a, "INSERT INTO t SELECT g FROM generate_series(1, 50000) g")
a.terminate()
check(wait_for(lambda: len(files()) == 1), "the ended session's file removed: %s" % files())
check(q(b, "SELECT count(*) FROM t") == [["0"]], "the other's table stays")
# After SIGKILL the files stay; the restart removes them.
s.kill()
check(len(files()) == 1, "a killed server's session file left: %s" % files())
s = Server()
check(files() == [], "the restart removed it: %s" % files())
c = client(s.port)
check(q(c, "SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'pg_temp%'") == [["0"]], "no temporary schema in the database")
c.terminate()
s.stop()

# SS-L5: a session's store makes no barrier. msql's (msqld's go through
# io_uring, which strace does not see): its writes are system calls.
if STRACE and MSQL:
    db = os.path.join(WORK, "l5.mdb")
    script = "\n".join([
        "CREATE TABLE d(k int);",
        "CREATE TEMP TABLE t(k int, v text);",
        "INSERT INTO t SELECT g, repeat('x', 200) FROM generate_series(1, 100000) g;",
        "DELETE FROM t WHERE k % 2 = 0;",
        "BEGIN;", "UPDATE t SET v = 'y';", "COMMIT;",
        "INSERT INTO d VALUES (1);", "CHECKPOINT;", ""])
    subprocess.run([STRACE, "-f", "-y", "-qq", "-e", "trace=fdatasync,fsync,pwritev2", "-o", TRACE, MSQL, db],
                   input=script, text=True, stdout=subprocess.DEVNULL, check=True,
                   env=dict(os.environ, TMPDIR=TMP))
    lines = open(TRACE).read().splitlines()
    syncs = [l for l in lines if "msql-session-" in l and ("fdatasync(" in l or "fsync(" in l or "RWF_DSYNC" in l)]
    check(syncs == [], "no barrier on a session's file: %s" % syncs[:5])
    # The trace sees barriers: the database's file is synced at its checkpoint.
    check(any(("fdatasync(" in l or "fsync(" in l) and "l5" in l for l in lines), "the trace sees the database's barriers: %s" % lines[:5])
    check(files() == [], "msql's session file removed: %s" % files())
else:
    print("strace or msql not found: SS-L5 skipped", flush=True)

# SS6 (docs/session-store-design.md, section 7): a spill is a container of the
# session's store, its IO msqld's io_uring: no file of its own (no O_TMPFILE),
# no pwrite or pread of a thread on the temporary directory's files.
if STRACE:
    trace6 = os.path.join(WORK, "trace6")
    s = Server(prefix=[STRACE, "-f", "-y", "-qq", "-o", trace6, "-e",
                       "trace=openat,pwrite64,pread64,pwritev,preadv,pwritev2,preadv2"])
    c = client(s.port)
    spill = ("SELECT k, count(*), max(m) FROM (SELECT g % 40000 AS k, md5(g::text) AS m "
             "FROM generate_series(1, 120000) g ORDER BY m) x GROUP BY k ORDER BY k")
    q(c, "SET work_mem = '1GB'")
    whole = q(c, spill)
    q(c, "SET work_mem = '64kB'")
    part = q(c, spill)
    check(part == whole and len(whole) == 40000, "spilled rows equal the rows in memory")
    c.terminate()
    s.kill()
    lines = open(trace6).read().splitlines()
    tmpfile = [l for l in lines if "O_TMPFILE" in l]
    check(tmpfile == [], "no spill file: %s" % tmpfile[:3])
    blocking = [l for l in lines if TMP in l and ("pwrite" in l or "pread" in l)]
    check(blocking == [], "no pwrite or pread on the temporary directory's files: %s" % blocking[:3])
    check(any(TMP in l and "msql-session-" in l for l in lines), "the trace sees the session's store opened: %s" % lines[:3])
else:
    print("strace not found: SS6 skipped", flush=True)

# SS7 (docs/session-store-design.md 8): a session on several threads. Its reads
# without a transaction run on its own thread, the rest on the home one; a
# store is used on the thread that made it only. A spilled read, then a
# spilled write and a temporary table at home, then a spilled read again
# (msqld aborted: "primitive used from two schedulers").
s = Server(args=["--threads", "4"])
clients = [client(s.port) for _ in range(4)]
spill_read = ("SELECT count(*), min(m) FROM (SELECT md5(g::text) AS m FROM generate_series(1, 60000) g "
              "ORDER BY m OFFSET 0) x")
q(clients[0], "CREATE TABLE IF NOT EXISTS w(k int)")
away = 0
for i, c in enumerate(clients):
    q(c, "SET work_mem = '64kB'")
    own = q(c, "SELECT msql_backend_thread()")
    first = q(c, spill_read)
    check(first[0][0] == "60000", "client %d: the spilled read's rows: %s" % (i, first))
    q(c, "INSERT INTO w SELECT k FROM (SELECT g AS k, md5(g::text) AS m FROM generate_series(1, 60000) g "
         "ORDER BY m OFFSET 0) x LIMIT 1")
    q(c, "BEGIN")
    home = q(c, "SELECT msql_backend_thread()")
    q(c, "COMMIT")
    away += own != home
    q(c, "CREATE TEMP TABLE t AS SELECT g AS k, md5(g::text) AS m FROM generate_series(1, 60000) g")
    check(q(c, "SELECT count(*), min(m) FROM (SELECT m FROM t ORDER BY m OFFSET 0) x") == first,
          "client %d: a temporary table's spilled read" % i)
    check(q(c, "DISCARD TEMP") is not None, "client %d: DISCARD TEMP" % i)
    check(q(c, spill_read) == first, "client %d: a spilled read again" % i)
check(away > 0, "a session ran on a thread other than the home one")
check(q(clients[0], "SELECT count(*) FROM w") == [[str(len(clients))]], "the writes")
for c in clients:
    c.terminate()
check(s.p.poll() is None, "msqld alive")
check(wait_for(lambda: files() == []), "the sessions' files removed: %s" % files())
s.stop()

# T-R2 (docs/session-store-review.md): spills of reads P5d moves to other
# threads, of statements cancelled, terminated and timed out, of portals left
# suspended by clients that went away; the server goes on, the files go.
import socket
import threading
s = Server(args=["--threads", "4", "--rebalance", "true"])
admin = client(s.port)
q(admin, "CREATE TABLE src AS SELECT g AS k, md5(g::text) AS m FROM generate_series(1, 30000) g")
spill = ("SELECT count(*), min(m), max(m) FROM (SELECT md5(g::text) AS m FROM generate_series(1, %d) g "
         "ORDER BY m OFFSET 0) x")
ref = q(admin, spill % 30000)
clients = [client(s.port) for _ in range(12)]
own = {}
for i, c in enumerate(clients):
    q(c, "SET work_mem = '64kB'")
    own[i] = q(c, "SELECT msql_backend_thread()")[0][0]
by_thread = {}
for i, t in own.items():
    by_thread.setdefault(t, []).append(i)
heavy = max(by_thread.values(), key=len)
stop, ran, bad = threading.Event(), {i: set() for i in heavy}, []


def load(i):
    while not stop.is_set():
        res, err = clients[i].query("SELECT msql_backend_thread(), count(*), min(m), max(m) FROM "
                                    "(SELECT md5(g::text) AS m FROM generate_series(1, 30000) g ORDER BY m OFFSET 0) x")
        if err is not None or [r[1:] for r in rows_of(res)] != [r for r in ref]:
            bad.append(err.fields if err else rows_of(res))
            return
        ran[i].add(rows_of(res)[0][0])


threads = [threading.Thread(target=load, args=(i,)) for i in heavy]
for t in threads:
    t.start()
time.sleep(3)
stop.set()
for t in threads:
    t.join(60)
check(not bad, "moved spilled reads: %s" % bad[:2])
check(len(heavy) < 2 or any(len(v) > 1 for v in ran.values()), "spilled reads moved: %s" % ran)
for c in clients:
    c.terminate()
for kind in ("cancel", "terminate", "timeout"):
    a = client(s.port)
    q(a, "SET work_mem = '64kB'")
    pid = q(a, "SELECT pg_backend_pid()")[0][0]
    if kind == "timeout":
        q(a, "SET statement_timeout = '300ms'")
    got = {}

    def run():
        try:
            got["r"] = a.query(spill % 1500000)
        except EOFError:
            got["r"] = None
    t = threading.Thread(target=run)
    t.start()
    time.sleep(0.4)
    if kind != "timeout":
        q(admin, "SELECT pg_%s_backend(%s)" % (kind, pid))
    t.join(60)
    if kind != "terminate":
        err = got["r"][1]
        check(err is not None and err.code == "57014", "%s mid-spill: %s" % (kind, err and err.fields))
        q(a, "SET statement_timeout = 0")
        check(q(a, spill % 30000) == ref, "%s: the session spills again" % kind)
        a.terminate()
for trial in range(6):
    c = client(s.port)
    q(c, "SET work_mem = '64kB'")
    if trial % 3 == 1:
        q(c, "BEGIN")
    if trial % 3 == 2:
        q(c, "CREATE TEMP TABLE t AS SELECT * FROM src")
    c.parse("SELECT m FROM src ORDER BY m", name="s1")
    c.bind(name="s1", portal="p1")
    c.execute("p1", 100)
    c.parse("SELECT count(*) FROM (SELECT m FROM src ORDER BY m DESC OFFSET 0) x", name="s2")
    c.bind(name="s2", portal="p2")
    c.execute("p2", 0)
    c.send(b"H")
    time.sleep(0.1)
    if trial % 2:
        c.sock.shutdown(socket.SHUT_RDWR)
    c.sock.close()
admin.terminate()
check(s.p.poll() is None, "msqld alive after moved, cancelled and abandoned spills")
check(wait_for(lambda: files() == [], 10), "the sessions' files removed: %s" % files())
s.stop()

if failures:
    print("%d failed" % len(failures))
    sys.exit(1)
print("session stores: ok")
