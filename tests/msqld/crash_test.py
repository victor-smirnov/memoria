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

# msqld killed (SIGKILL) under committing writers and DDL (docs/system-review.md,
# X-R5): after each restart every acknowledged commit is there, no statement
# never sent is, the balances' sum holds, the indexes agree with their tables,
# a sequence never goes back, and acknowledged CREATE / DROP TABLE and
# DATABASE stand. Two databases, a small cache budget (evictions mid-write).
#
#   crash_test.py MSQLD WORKDIR [ROUNDS]

import os
import random
import shutil
import signal
import subprocess
import sys
import threading
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
ROUNDS = int(sys.argv[3]) if len(sys.argv) > 3 else 6

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_crash_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of = _ns["Client"], _ns["rows_of"]

shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
DATA = os.path.join(WORK, "data")
env = dict(os.environ, TMPDIR=WORK)


class Server:
    def __init__(self):
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--data", DATA, "--threads", "4", "--cache-budget", "8"],
                                  stdout=subprocess.PIPE, stderr=subprocess.DEVNULL, text=True, env=env)
        self.port = int(self.p.stdout.readline().split("127.0.0.1:")[1].split(",")[0])


def client(port, db="postgres"):
    return Client(port, user="postgres", params={"database": db})


def q(c, sql):
    res, err = c.query(sql)
    if err:
        raise RuntimeError("%s: %s" % (sql[:80], err.fields))
    return rows_of(res)


DBS = ("postgres", "d2")
server = Server()
q(client(server.port), "CREATE DATABASE d2")
for db in DBS:
    x = client(server.port, db)
    q(x, "CREATE TABLE acct(id int PRIMARY KEY, bal bigint NOT NULL, note text)")
    q(x, "CREATE INDEX acct_bal ON acct(bal)")
    q(x, "CREATE TABLE log(n bigserial PRIMARY KEY, w int, k int, payload text)")
    q(x, "INSERT INTO acct SELECT x, 1000, md5(x::text) FROM generate_series(1, 2000) x")
    x.terminate()

lock = threading.Lock()
acked = {db: set() for db in DBS}      # (writer, k) of the log rows committed
inflight = {db: set() for db in DBS}   # sent, not acknowledged: either way
maxseq = {db: 0 for db in DBS}
tables, tables_inflight = {}, {}       # table: rows (None: dropped)
dbs, dbs_inflight = {}, {}             # database: present
problems = []


def writer(w, port, db, stop):
    rnd = random.Random(w)
    try:
        cl = client(port, db)
    except OSError:
        return
    k = 0
    while not stop.is_set():
        k += 1
        a, b, amt = rnd.randrange(1, 2001), rnd.randrange(1, 2001), rnd.randrange(1, 50)
        big = "x" * rnd.choice([10, 3000, 40000])
        kind = rnd.random()
        if kind < 0.6:
            sql = ("BEGIN; UPDATE acct SET bal = bal - %d WHERE id = %d; UPDATE acct SET bal = bal + %d WHERE id = %d; "
                   "INSERT INTO log(w, k, payload) VALUES (%d, %d, '%s'); COMMIT;" % (amt, a, amt, b, w, k, big))
        elif kind < 0.8:
            sql = "INSERT INTO log(w, k, payload) VALUES (%d, %d, '%s')" % (w, k, big)
        else:
            sql = ("BEGIN; UPDATE acct SET note = md5(note) WHERE id %% 50 = %d; INSERT INTO log(w, k, payload) "
                   "SELECT %d, %d, string_agg(note, '') FROM acct WHERE id < 200; COMMIT;" % (rnd.randrange(50), w, k))
        with lock:
            inflight[db].add((w, k))
        try:
            res, err = cl.query(sql)
        except (OSError, EOFError):
            return
        if err:
            if err.fields.get("C") in ("55P03", "40001"):
                with lock:
                    inflight[db].discard((w, k))
                try:
                    cl.query("ROLLBACK")
                except (OSError, EOFError):
                    return
                continue
            return
        with lock:
            inflight[db].discard((w, k))
            acked[db].add((w, k))


def ddl(port, stop, r):
    rnd = random.Random(1000 + r)
    try:
        cl = client(port)
    except OSError:
        return
    i = 0
    while not stop.is_set():
        i += 1
        op = rnd.random()
        try:
            if op < 0.8:
                name = "t%d_%d" % (r, i % 5)
                if op < 0.5:
                    n = rnd.randrange(1, 3000)
                    sql = ("BEGIN; DROP TABLE IF EXISTS {0}; CREATE TABLE {0}(a int PRIMARY KEY, b text); CREATE INDEX ON {0}(b); "
                           "INSERT INTO {0} SELECT x, md5(x::text) FROM generate_series(1, {1}) x; COMMIT;").format(name, n)
                    want = n
                else:
                    sql, want = "DROP TABLE IF EXISTS %s" % name, None
                tables_inflight[name] = want
                res, err = cl.query(sql)
                if err:
                    if err.fields.get("C") in ("55P03", "40001", "25P02"):
                        cl.query("ROLLBACK")
                        tables_inflight.pop(name, None)
                        continue
                    problems.append("%s: %s" % (sql[:60], err.fields))
                    return
                tables[name] = want
                tables_inflight.pop(name, None)
            else:
                d = "db%d_%d" % (r, i % 3)
                want = not dbs.get(d, False)
                dbs_inflight[d] = want
                res, err = cl.query(("CREATE DATABASE %s" if want else "DROP DATABASE %s") % d)
                if err:
                    problems.append("database %s: %s" % (d, err.fields))
                    return
                dbs[d] = want
                dbs_inflight.pop(d, None)
        except (OSError, EOFError):
            return


def verify(port, r):
    for db in DBS:
        x = client(port, db)
        if q(x, "SELECT count(*), sum(bal) FROM acct") != [["2000", "2000000"]]:
            problems.append("round %d, %s: the balances %s" % (r, db, q(x, "SELECT count(*), sum(bal) FROM acct")))
        if q(x, "SELECT count(*) FROM acct WHERE bal >= -1000000") != [["2000"]]:
            problems.append("round %d, %s: the index on bal disagrees" % (r, db))
        rows = q(x, "SELECT w, k, n FROM log")
        have = {(int(w), int(k)) for w, k, _ in rows}
        if acked[db] - have:
            problems.append("round %d, %s: %d acknowledged commits lost" % (r, db, len(acked[db] - have)))
        if have - acked[db] - inflight[db]:
            problems.append("round %d, %s: %d rows never sent" % (r, db, len(have - acked[db] - inflight[db])))
        if len(have) != len(rows):
            problems.append("round %d, %s: duplicated log rows" % (r, db))
        acked[db] |= have
        inflight[db].clear()
        n = max([int(row[2]) for row in rows] or [0])
        nxt = int(q(x, "SELECT nextval('log_n_seq')")[0][0])
        if nxt <= n or nxt < maxseq[db]:
            problems.append("round %d, %s: nextval %d after %d (max n %d)" % (r, db, nxt, maxseq[db], n))
        maxseq[db] = nxt
        x.terminate()
    x = client(port)
    for name, want in list(tables.items()):
        res, err = x.query("SELECT count(*) FROM %s" % name)
        got = None if err else int(rows_of(res)[0][0])
        if got != want and not (name in tables_inflight and got == tables_inflight[name]):
            problems.append("round %d: table %s has %s rows, want %s" % (r, name, got, want))
        elif got is not None and q(x, "SELECT count(*) FROM %s WHERE b >= ''" % name) != [[str(got)]]:
            problems.append("round %d: the index of %s disagrees" % (r, name))
        tables[name] = got
    have = {row[0] for row in q(x, "SELECT datname FROM pg_database")}
    for d, want in list(dbs.items()):
        if (d in have) != want and not (d in dbs_inflight and (d in have) == dbs_inflight[d]):
            problems.append("round %d: database %s present %s, want %s" % (r, d, d in have, want))
        dbs[d] = d in have
    tables_inflight.clear()
    dbs_inflight.clear()
    x.terminate()


for r in range(ROUNDS):
    stop = threading.Event()
    threads = [threading.Thread(target=writer, args=(w + 100 * r, server.port, DBS[w % 2], stop)) for w in range(8)]
    threads.append(threading.Thread(target=ddl, args=(server.port, stop, r)))
    for t in threads:
        t.start()
    time.sleep(random.Random(r).uniform(0.5, 2.0))
    os.kill(server.p.pid, signal.SIGKILL)
    server.p.wait()
    stop.set()
    for t in threads:
        t.join()
    server = Server()
    verify(server.port, r)
    print("round %d: acknowledged %d + %d, problems %d" % (r, len(acked["postgres"]), len(acked["d2"]), len(problems)), flush=True)

server.p.terminate()
server.p.wait(timeout=120)
if sum(len(a) for a in acked.values()) == 0:
    problems.append("no commit was acknowledged: the load did not run")
if problems:
    print("FAILED:\n" + "\n".join(problems[:20]))
    sys.exit(1)
shutil.rmtree(WORK, ignore_errors=True)
print("ok")
