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

# Series 13 H-R13 (docs/pg-gaps-cluster-review.md): CL4, CL5 as an attacker.
# msqld --data DIR on four threads, clients on many. The attacks:
# - role statements from many databases and clients at once;
# - DROP ROLE racing GRANTs and owners of other databases (no reference may
#   outlive its role: L3);
# - CONNECTION LIMIT under a burst of logins;
# - ALLOW_CONNECTIONS and templates while sessions are in;
# - a Query of several statements (one implicit transaction) with role
#   statements;
# - SIGKILL under two-phase commits of many databases: every acknowledged
#   commit has its role and its row, no commit has one without the other (L2).
#
#   cluster_hostile_test.py MSQLD WORKDIR

import os
import random
import shutil
import signal
import sys
import threading
import time

_here = os.path.dirname(os.path.abspath(__file__))
_src = open(os.path.join(_here, "cluster_test.py")).read()
_ns = {"__name__": "cluster_hostile", "__file__": os.path.join(_here, "cluster_test.py")}
exec(compile(_src[:_src.index("\ndef main():")], "cluster_test.py", "exec"), _ns)
Server, q, error_of, connect, login_error, logs_in_soon = (_ns[k] for k in ("Server", "q", "error_of", "connect", "login_error", "logs_in_soon"))
check, failures, PgError = _ns["check"], _ns["failures"], _ns["PgError"]
WORK = _ns["WORK"]

# The SQLSTATEs a role statement may meet under concurrency.
EXPECTED = {"42710", "42704", "40001", "55P03", "40P01", "2BP01", "23505", "0LP01", "42P07"}


def run(c, sql):
    """The statement's SQLSTATE ('' on success)."""
    res, err = c.query(sql)
    if err and err.fields.get("C") not in EXPECTED:
        sys.stderr.write("unexpected: %s: %s\n" % (sql, err.fields))
    return err.fields.get("C", "?") if err else ""


def dangling_acl(c):
    """ACL items whose grantee is no role (an OID shown for a name)."""
    return q(c, "SELECT count(*) FROM (SELECT (aclexplode(relacl)).grantee g FROM pg_class WHERE relacl IS NOT NULL) a"
                " WHERE a.g <> 0 AND a.g NOT IN (SELECT oid FROM pg_roles)")


def concurrent_roles(s):
    pg = connect(s.port, "postgres")
    dbs = ["h1", "h2", "h3"]
    for d in dbs:
        q(pg, "CREATE DATABASE " + d)
    for d in dbs:
        c = connect(s.port, d)
        q(c, "CREATE TABLE t (x int)")
        c.terminate()
    unexpected = []
    lock = threading.Lock()

    def worker(i):
        rnd = random.Random(i)
        c = connect(s.port, dbs[i % len(dbs)])
        q(c, "SET lock_timeout = '2s'")
        for k in range(60):
            r = "hr%d" % rnd.randrange(8)
            op = rnd.randrange(6)
            if op == 0:
                st = run(c, "CREATE ROLE %s" % r)
            elif op == 1:
                st = run(c, "DROP ROLE %s" % r)
            elif op == 2:
                st = run(c, "GRANT SELECT ON t TO %s" % r)
            elif op == 3:
                st = run(c, "REVOKE ALL ON t FROM %s" % r)
            elif op == 4:
                st = run(c, "BEGIN")
                st = st or run(c, "CREATE ROLE %s" % r)
                st = st or run(c, "INSERT INTO t VALUES (%d)" % k)
                st = st or run(c, "GRANT INSERT ON t TO %s" % r)
                run(c, "COMMIT" if not st else "ROLLBACK")
            else:
                st = run(c, "GRANT hr%d TO %s" % (rnd.randrange(8), r))
                if st in ("0LP01", "42704", "2BP01", "42710", "40001", "55P03", "40P01", "") or st == "ERRCYCLE":
                    pass
            if st and st not in EXPECTED:
                with lock:
                    unexpected.append((st, r, op))
        c.terminate()

    threads = [threading.Thread(target=worker, args=(i,)) for i in range(9)]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    check(not unexpected, "role statements under concurrency: only the expected errors: %s" % unexpected[:5])
    # One cluster: every database sees the same roles; no ACL names a role gone.
    seen = []
    for d in dbs + ["postgres"]:
        c = connect(s.port, d)
        seen.append(q(c, "SELECT rolname FROM pg_roles WHERE rolname LIKE 'hr%' ORDER BY 1"))
        check(dangling_acl(c) == [["0"]], "no ACL item of a role gone in %s" % d)
        c.terminate()
    check(all(x == seen[0] for x in seen), "the databases see one set of roles: %s" % seen)
    pg.terminate()


def drop_role_races(s):
    """DROP ROLE in one database while others GRANT to it and make it an owner."""
    pg = connect(s.port, "postgres")
    q(pg, "CREATE DATABASE dr1")
    q(pg, "CREATE DATABASE dr2")
    a = connect(s.port, "dr1")
    q(a, "CREATE TABLE t (x int)")
    b = connect(s.port, "dr2")
    stop = threading.Event()
    states = []

    def granter():
        c = connect(s.port, "dr1")
        i = 0
        while not stop.is_set():
            i += 1
            st = run(c, "GRANT SELECT ON t TO victim")
            st2 = run(c, "CREATE TABLE o%d (x int)" % i)
            st3 = run(c, "ALTER TABLE o%d OWNER TO victim" % i) if not st2 else st2
            states.extend([st, st3])
        c.terminate()

    def owner_dropper():
        c = connect(s.port, "dr1")
        while not stop.is_set():
            st = run(c, "REASSIGN OWNED BY victim TO postgres")
            st2 = run(c, "DROP OWNED BY victim")
            states.extend([st, st2])
        c.terminate()

    ts = [threading.Thread(target=granter), threading.Thread(target=owner_dropper)]
    for t in ts:
        t.start()
    drops = 0
    end = time.time() + 6
    while time.time() < end:
        run(b, "CREATE ROLE victim")
        st = run(b, "DROP ROLE victim")
        if st == "":
            drops += 1
            # Gone: nothing of dr1's may refer to it.
            check(dangling_acl(a) == [["0"]], "a GRANT raced past DROP ROLE")
            o = q(a, "SELECT count(*) FROM pg_class WHERE relowner NOT IN (SELECT oid FROM pg_roles)")
            check(o == [["0"]], "an owner raced past DROP ROLE: %s" % o)
        else:
            check(st in ("2BP01", "40001", "55P03", "40P01"), "DROP ROLE's error: %s" % st)
    stop.set()
    for t in ts:
        t.join()
    bad = [x for x in states if x and x not in EXPECTED]
    check(not bad, "the racers' errors: %s" % sorted(set(bad))[:5])
    check(drops > 0, "DROP ROLE succeeded at least once")
    for c in (pg, a, b):
        c.terminate()


def connection_limit_burst(s):
    pg = connect(s.port, "postgres")
    q(pg, "CREATE DATABASE lim")
    q(pg, "CREATE ROLE lu LOGIN")
    q(pg, "ALTER DATABASE lim CONNECTION LIMIT 3")
    q(pg, "CREATE ROLE lr LOGIN CONNECTION LIMIT 2")
    held, refused, other = [], [], []
    lock = threading.Lock()

    def login(db, user):
        try:
            c = connect(s.port, db, user)
        except PgError as e:
            with lock:
                (refused if e.fields.get("C") == "53300" else other).append(e.fields.get("C"))
            return
        with lock:
            held.append(c)

    ts = [threading.Thread(target=login, args=("lim", "lu")) for _ in range(12)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    check(len(held) == 3 and len(refused) == 9 and not other,
          "a burst of 12 logins under CONNECTION LIMIT 3: %d in, %d refused, %s" % (len(held), len(refused), other))
    for c in held:
        c.terminate()
    held.clear(); refused.clear()
    time.sleep(0.3)
    ts = [threading.Thread(target=login, args=("postgres", "lr")) for _ in range(8)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    check(len(held) == 2 and len(refused) == 6 and not other,
          "a burst of 8 logins of a role with CONNECTION LIMIT 2: %d in, %d refused, %s" % (len(held), len(refused), other))
    for c in held:
        c.terminate()
    # Lowered under the sessions in: they stay, new ones wait for the count.
    time.sleep(0.3)
    x = [connect(s.port, "lim", "lu") for _ in range(3)]
    q(pg, "ALTER DATABASE lim CONNECTION LIMIT 1")
    check(q(x[0], "SELECT 1") == [["1"]], "a session past a lowered limit goes on")
    check(login_error(s.port, "lim", "lu").get("C") == "53300", "no new login past the lowered limit")
    for c in x:
        c.terminate()
    check(logs_in_soon(s.port, "lim", "lu") == {}, "a login once the sessions left")
    # ALLOW_CONNECTIONS false with a session in: it goes on; a template copied
    # with a session in it is refused (55006). The probe's session above
    # leaves the server a moment after its client ends it (limit 1): retried.
    y = None
    for _ in range(50):
        try:
            y = connect(s.port, "lim", "lu")
            break
        except PgError as e:
            if e.fields.get("C") != "53300":
                raise
            time.sleep(0.05)
    check(y is not None, "a login once the probe's session left")
    q(pg, "ALTER DATABASE lim ALLOW_CONNECTIONS false")
    check(q(y, "SELECT 2") == [["2"]], "a session in a database closed to logins goes on")
    e = error_of(pg, "CREATE DATABASE lim2 TEMPLATE lim")
    check(e.get("C") == "55006" and e.get("M") == 'source database "lim" is being accessed by other users', "a template in use: %s" % e)
    y.terminate()
    time.sleep(0.3)
    e = error_of(pg, "CREATE DATABASE lim2 TEMPLATE lim")
    check(e == {}, "a template no one is in is copied: %s" % e)
    e = error_of(pg, "DROP DATABASE lim")
    check(e == {}, "a database closed to logins is dropped: %s" % e)
    pg.terminate()


def implicit_transaction(s):
    pg = connect(s.port, "postgres")
    q(pg, "CREATE TABLE it (x int)")
    res, err = pg.query("CREATE ROLE imp1; INSERT INTO it VALUES (1); CREATE ROLE imp1")
    check(err is not None and err.fields.get("C") == "42710", "the third statement fails: %s" % (err and err.fields))
    check(q(pg, "SELECT count(*) FROM pg_roles WHERE rolname = 'imp1'") == [["0"]], "a Query's statements are one transaction: no role")
    check(q(pg, "SELECT count(*) FROM it") == [["0"]], "a Query's statements are one transaction: no row")
    res, err = pg.query("CREATE ROLE imp2; INSERT INTO it VALUES (2)")
    check(err is None, "both statements: %s" % (err and err.fields))
    check(q(pg, "SELECT count(*) FROM pg_roles WHERE rolname = 'imp2'") == [["1"]] and q(pg, "SELECT count(*) FROM it") == [["1"]],
          "a Query of a role and a row: both")
    pg.terminate()


def kill_under_two_phase(data):
    """SIGKILL while clients of four databases commit roles with rows."""
    s = Server("--data", data)
    pg = connect(s.port, "postgres")
    dbs = ["k1", "k2", "k3", "k4"]
    for d in dbs:
        q(pg, "CREATE DATABASE " + d)
        c = connect(s.port, d)
        q(c, "CREATE TABLE t (i int)")
        c.terminate()
    pg.terminate()
    acked = {d: [] for d in dbs}
    stop = threading.Event()

    def writer(d, base):
        try:
            c = connect(s.port, d)
            q(c, "SET lock_timeout = '5s'")
        except Exception:
            return
        i = base
        while not stop.is_set():
            i += 1
            try:
                st = run(c, "BEGIN")
                st = st or run(c, "CREATE ROLE kr_%s_%d" % (d, i))
                st = st or run(c, "INSERT INTO t VALUES (%d)" % i)
                if st:
                    run(c, "ROLLBACK")
                    continue
                if run(c, "COMMIT") == "":
                    acked[d].append(i)
            except Exception:
                return

    ts = [threading.Thread(target=writer, args=(d, k * 100000)) for k, d in enumerate(dbs)]
    for t in ts:
        t.start()
    time.sleep(3)
    s.p.send_signal(signal.SIGKILL)
    s.p.wait(timeout=60)
    stop.set()
    for t in ts:
        t.join()
    check(sum(len(v) for v in acked.values()) > 0, "commits were acknowledged before the kill")

    s = Server("--data", data)
    pg = connect(s.port, "postgres")
    roles = set(r[0] for r in q(pg, "SELECT rolname FROM pg_roles WHERE rolname LIKE 'kr\\_%'"))
    for d in dbs:
        c = connect(s.port, d)
        rows = set(int(r[0]) for r in q(c, "SELECT i FROM t"))
        mine = set(int(r.rsplit("_", 1)[1]) for r in roles if r.startswith("kr_%s_" % d))
        check(rows == mine, "L2 in %s after SIGKILL: rows without roles %s, roles without rows %s"
              % (d, sorted(rows - mine)[:5], sorted(mine - rows)[:5]))
        lost = [i for i in acked[d] if i not in rows]
        check(not lost, "acknowledged commits of %s lost: %s" % (d, lost[:5]))
        c.terminate()
    # The cluster goes on.
    q(pg, "CREATE ROLE after_kill")
    pg.terminate()
    s.stop()
    check("in doubt" not in s.err or "kept" in s.err or "dropped" in s.err, "the resolution is reported: %s" % s.err[-300:])


def main():
    data = os.path.join(WORK, "data_hostile")
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data)
    concurrent_roles(s)
    drop_role_races(s)
    connection_limit_burst(s)
    implicit_transaction(s)
    s.stop()
    # A restart after all that: one cluster, the same roles from every database.
    s = Server("--data", data)
    pg = connect(s.port, "postgres")
    check(dangling_acl(pg) == [["0"]], "no dangling ACL after a restart")
    pg.terminate()
    s.stop()

    kdata = os.path.join(WORK, "data_kill")
    for round_ in range(3):
        shutil.rmtree(kdata, ignore_errors=True)
        kill_under_two_phase(kdata)

    if failures:
        sys.stderr.write("%d failure(s)\n" % len(failures))
        sys.exit(1)
    print("cluster_hostile: ok")


main()
