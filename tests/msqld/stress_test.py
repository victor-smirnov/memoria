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

# msqld under mixed load (docs/system-review.md, X-R3): sessions on six
# threads over two databases running sorts, aggregates and joins past
# work_mem, updates, top-N; clients streaming a result and reading it or
# vanishing (RST); pg_cancel_backend and pg_terminate_backend at random;
# domains switched; msql_caches read. Every error must be one the load
# causes (57014, 57P01, 55P03, ...), every result its row count, and the
# server must stop cleanly; on build/tsan, with no data race reported.
#
#   stress_test.py MSQLD WORKDIR [SECONDS]

import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import threading
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
DURATION = float(sys.argv[3]) if len(sys.argv) > 3 else 20.0

# The protocol's client of msqld_test.py, without its tests.
_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_stress_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of = _ns["Client"], _ns["rows_of"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
env = dict(os.environ, TMPDIR=WORK, TSAN_OPTIONS="halt_on_error=0 exitcode=66")
server = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--data", os.path.join(WORK, "data"), "--threads", "6", "--cache-budget", "64"],
                          stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=env)
port = int(server.stdout.readline().split("127.0.0.1:")[1].split(",")[0])


def client(db="postgres"):
    return Client(port, user="postgres", params={"database": db})


def q(c, sql):
    res, err = c.query(sql)
    if err:
        raise RuntimeError("%s: %s" % (sql[:80], err.fields))
    return rows_of(res)


c = client()
q(c, "CREATE DATABASE d2")
for db in ("postgres", "d2"):
    x = client(db)
    q(x, "CREATE TABLE t(k int PRIMARY KEY, g int, s text)")
    q(x, "INSERT INTO t SELECT x, x % 997, md5(x::text) FROM generate_series(1, 60000) x")
    x.terminate()

stop = time.time() + DURATION
errors, counts, lock = [], {}, threading.Lock()
EXPECTED = {"57014", "57P01", "55P03", "40001", "25P02"}
QUERIES = [
    ("sort", "SELECT k, s FROM t ORDER BY s DESC LIMIT 3 OFFSET 30000", 3),
    ("agg", "SELECT count(*) FROM (SELECT g, max(s), string_agg(s, ',' ORDER BY k) FROM t GROUP BY g) q", 1),
    ("join", "SELECT count(*) FROM t a JOIN t b ON a.k = b.g", 1),
    ("md5", "SELECT count(*) FROM (SELECT md5(s) FROM t) q", 1),
    ("write", "UPDATE t SET s = md5(s) WHERE k % 97 = NN", None),
    ("topn", "SELECT k FROM t ORDER BY g, k LIMIT 10", 10),
]


def note(k):
    with lock:
        counts[k] = counts.get(k, 0) + 1


def worker(i):
    rnd = random.Random(i)
    db = "postgres" if i % 2 else "d2"
    cl = None
    while time.time() < stop:
        try:
            if cl is None:
                cl = client(db)
                q(cl, "SET work_mem = '64kB'")
            name, sql, nrows = rnd.choice(QUERIES)
            res, err = cl.query(sql.replace("NN", str(rnd.randrange(97))))
        except (OSError, EOFError, RuntimeError):
            note("connection lost")   # pg_terminate_backend's
            cl = None
            continue
        if err:
            if err.fields.get("C") in EXPECTED:
                note(err.fields.get("C"))
            else:
                errors.append("%s: %s" % (name, err.fields))
            continue
        if nrows is not None and len(rows_of(res)) != nrows:
            errors.append("%s: %d rows" % (name, len(rows_of(res))))
        note(name)


def streamer(i):
    rnd = random.Random(100 + i)
    while time.time() < stop:
        try:
            cl = client()
            q(cl, "SET work_mem = '64kB'")
            cl.send(b"Q", b"SELECT k, s FROM t ORDER BY s\0")
            time.sleep(rnd.random() * 0.5)
            if rnd.random() < 0.5:
                cl.results()
                note("stream read")
            else:
                cl.sock.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack("ii", 1, 0))
                cl.sock.close()
                note("stream reset")
        except (OSError, EOFError, RuntimeError):
            note("stream ended")


def signaller():
    rnd = random.Random(7)
    sc = client()
    while time.time() < stop:
        pids = [r[0] for r in q(sc, "SELECT pid FROM pg_stat_activity WHERE state = 'active' AND pid <> pg_backend_pid()")]
        if pids:
            f = "pg_terminate_backend" if rnd.random() < 0.3 else "pg_cancel_backend"
            q(sc, "SELECT %s(%s)" % (f, rnd.choice(pids)))
            note(f)
        if rnd.random() < 0.1:
            q(sc, "SELECT msql_set_domains('%s')" % rnd.choice(["numa", "l3"]))
        if rnd.random() < 0.1:
            q(sc, "SELECT * FROM msql_caches")
        time.sleep(0.05)


threads = [threading.Thread(target=worker, args=(i,)) for i in range(10)]
threads += [threading.Thread(target=streamer, args=(i,)) for i in range(3)]
threads += [threading.Thread(target=signaller)]
for t in threads:
    t.start()
for t in threads:
    t.join()
total = q(client(), "SELECT count(*) FROM t")
server.terminate()
try:
    server.wait(timeout=120)
except subprocess.TimeoutExpired:
    server.kill()
    errors.append("the server did not stop in 120 s")
stderr = server.stderr.read()
races = stderr.count("WARNING: ThreadSanitizer")
print("counts:", sorted(counts.items()))
if races:
    errors.append("%d ThreadSanitizer reports:\n%s" % (races, stderr[stderr.index("WARNING: ThreadSanitizer"):][:4000]))
if total != [["60000"]]:
    errors.append("the table after the load: %s" % total)
if server.returncode != 0:
    errors.append("the server's exit code %s" % server.returncode)
if counts.get("sort", 0) == 0 or counts.get("pg_terminate_backend", 0) == 0:
    errors.append("the load did not run: %s" % counts)
if errors:
    print("FAILED:", "\n".join(errors[:10]))
    sys.exit(1)
shutil.rmtree(WORK, ignore_errors=True)
print("ok")
