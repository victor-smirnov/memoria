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

# Branches in msqld (docs/sql-branches-design.md, BR2): `db/branch` at the
# connection, memoria_checkout, a branch in use not deleted (BR-L6), writers
# of two branches at once (BR-L7) and each branch's serial equivalence
# (BR-L8) with sessions on four threads.
#
#   branches_test.py MSQLD WORKDIR

import os
import shutil
import sys
import threading
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]

_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_branches_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Server, Client, PgError, rows_of, check = _ns["Server"], _ns["Client"], _ns["PgError"], _ns["rows_of"], _ns["check"]


def q(c, sql):
    res, err = c.query(sql)
    check(err is None, "%s: %s" % (sql, err and err.fields))
    return rows_of(res)


def state(c, sql):
    res, err = c.query(sql)
    return err.fields.get("C") if err else None


def connect(port, dbname):
    return Client(port, params={"database": dbname})


def connect_error(port, dbname):
    try:
        c = connect(port, dbname)
    except PgError as e:
        return e.fields.get("C"), e.fields.get("M")
    except Exception as e:   # the server closed after its ErrorResponse
        return "closed", str(e)
    c.terminate()
    return None, None


def branches_basics(port):
    c = connect(port, "app")
    q(c, "CREATE TABLE t (k int PRIMARY KEY, v text)")
    q(c, "INSERT INTO t VALUES (1, 'a')")
    q(c, "SELECT memoria_branch('f')")
    check(q(c, "SELECT memoria_active_branch()") == [["main"]], "main's session is of main")

    # `db/branch` at the connection.
    f = connect(port, "app/f")
    check(q(f, "SELECT memoria_active_branch()") == [["f"]], "app/f's session is of f")
    check(q(f, "SELECT current_database()") == [["app/f"]], "current_database() names the branch")
    q(f, "INSERT INTO t VALUES (2, 'f')")
    q(c, "INSERT INTO t VALUES (3, 'main')")
    check(q(c, "SELECT k FROM t ORDER BY k") == [["1"], ["3"]], "BR-L2: main's rows")
    check(q(f, "SELECT k FROM t ORDER BY k") == [["1"], ["2"]], "BR-L2: f's rows")
    check(q(f, "SELECT name, made_from FROM memoria_branches ORDER BY name") == [["f", "main"], ["main", None]],
          "memoria_branches")

    code, msg = connect_error(port, "app/nowhere")
    check(code == "3D000" and "nowhere" in (msg or ""), "an unknown branch at the connection: %s %s" % (code, msg))

    # BR-L6: a branch with a session is not deleted.
    check(state(c, "SELECT memoria_branch_delete('f')") == "55006", "a branch in use is not deleted")
    f.terminate()
    deleted = False
    for _ in range(100):
        if state(c, "SELECT memoria_branch_delete('f')") is None:
            deleted = True
            break
        time.sleep(0.05)
    check(deleted, "a branch with no session is deleted")
    check(q(c, "SELECT name FROM memoria_branches") == [["main"]], "f gone")
    code, _ = connect_error(port, "app/f")
    check(code == "3D000", "a deleted branch is not connected to: %s" % code)

    # memoria_checkout: the session goes on in the branch, its settings with it.
    q(c, "SELECT memoria_branch('g')")
    g = connect(port, "app/g")
    q(g, "INSERT INTO t VALUES (10, 'g')")
    q(c, "SET application_name = 'brancher'")
    q(c, "BEGIN")
    check(state(c, "SELECT memoria_checkout('g')") == "25001", "no checkout in a transaction block")
    q(c, "ROLLBACK")
    check(state(c, "SELECT memoria_checkout('nowhere')") == "3D000", "no checkout to an unknown branch")
    q(c, "SELECT memoria_checkout('g')")
    check(q(c, "SELECT memoria_active_branch()") == [["g"]], "checked out g")
    check(q(c, "SELECT k FROM t ORDER BY k") == [["1"], ["3"], ["10"]], "g's rows after the checkout")
    check(q(c, "SHOW application_name") == [["brancher"]], "the settings go with the checkout")
    q(c, "SELECT memoria_checkout('main')")
    check(q(c, "SELECT memoria_active_branch()") == [["main"]], "back on main")
    check(q(c, "SELECT k FROM t ORDER BY k") == [["1"], ["3"]], "main's rows again")
    g.terminate()
    c.terminate()


def two_writers(port):
    """BR-L7, BR-L8: writers of two branches at once, each from several
    sessions; every acknowledged commit read by a new session of its branch."""
    c = connect(port, "app")
    q(c, "CREATE TABLE w (b text, n int)")
    q(c, "SELECT memoria_branch('w2')")
    errors = []
    per = 40

    def writer(branch, k):
        try:
            cl = connect(port, "app" if branch == "main" else "app/" + branch)
            for i in range(per):
                q(cl, "INSERT INTO w VALUES ('%s', %d)" % (branch, k * 1000 + i))
                # Serial equivalence: a commit acknowledged is read by another session.
                r = connect(port, "app" if branch == "main" else "app/" + branch)
                n = int(q(r, "SELECT count(*) FROM w WHERE n = %d" % (k * 1000 + i))[0][0])
                r.terminate()
                if n != 1:
                    errors.append("%s: commit %d not read (%d)" % (branch, i, n))
            cl.terminate()
        except Exception as e:   # noqa
            errors.append("%s %d: %s" % (branch, k, e))

    ts = [threading.Thread(target=writer, args=(b, k)) for b in ("main", "w2") for k in range(3)]
    for t in ts:
        t.start()
    for t in ts:
        t.join()
    check(not errors, "writers: %s" % errors[:5])
    w2 = connect(port, "app/w2")
    check(q(c, "SELECT b, count(*) FROM w GROUP BY b") == [["main", str(3 * per)]], "main's commits only on main")
    check(q(w2, "SELECT b, count(*) FROM w GROUP BY b") == [["w2", str(3 * per)]], "w2's commits only on w2")
    w2.terminate()
    c.terminate()


def drop_with_branch_sessions(port):
    """DROP DATABASE waits for (or refuses with) the sessions of its branches."""
    c = connect(port, "postgres")
    q(c, "CREATE DATABASE gone")
    m = connect(port, "gone")
    q(m, "SELECT memoria_branch('x')")
    m.terminate()
    x = connect(port, "gone/x")
    check(state(c, "DROP DATABASE gone") == "55006", "a branch's session holds its database")
    x.terminate()
    dropped = False
    for _ in range(100):
        if state(c, "DROP DATABASE gone") is None:
            dropped = True
            break
        time.sleep(0.05)
    check(dropped, "dropped once the branch's session ended")
    c.terminate()


def review_g_r1(port):
    """G-R1: a function that calls memoria_branch, from sessions on other
    threads (it ran there and used the store off its thread: the server
    aborted); a branch's operation waits for the writer by lock_timeout."""
    c = connect(port, "app")
    q(c, "CREATE FUNCTION mkb(n text) RETURNS int LANGUAGE sql AS $$ SELECT memoria_branch(n) $$")
    q(c, "CREATE FUNCTION nb() RETURNS bigint LANGUAGE sql STABLE AS $$ SELECT count(*) FROM memoria_branches $$")
    others = [connect(port, "app") for _ in range(6)]
    for i, o in enumerate(others):
        q(o, "SELECT mkb('fr%d')" % i)
        check(int(q(o, "SELECT nb()")[0][0]) >= i + 2, "a function reading memoria_branches on any thread")
    # By the extended protocol too (Parse, Bind, Execute).
    for i, o in enumerate(others):
        o.parse("SELECT mkb($1)")
        o.bind(params=("fx%d" % i,))
        o.execute()
        res, err = o.sync()
        got = [r for r in res if r[1]]
        check(err is None and len(got) == 1 and got[0][1] == [[b"0"]],
              "a call of mkb by Execute: %s %s" % (res, err and err.fields))
    w = connect(port, "app")
    q(w, "BEGIN")
    q(w, "CREATE TABLE gr1 (x int)")
    q(c, "SET lock_timeout = '200ms'")
    check(state(c, "SELECT memoria_branch('waits')") == "55P03", "a branch's making waits by lock_timeout")
    q(w, "COMMIT")
    for o in others:
        o.terminate()
    w.terminate()
    c.terminate()


def review_g_r6(port):
    """G-R6: a branch's name of 63 bytes is connected to (the startup cut
    `db/branch` as a whole to 63 bytes); with a point too."""
    c = connect(port, "app")
    long = "y" * 63
    q(c, "SELECT memoria_branch('%s')" % long)
    b = connect(port, "app/" + long)
    check(q(b, "SELECT memoria_active_branch()") == [[long]], "the long branch")
    p = q(b, "SELECT memoria_snapshot()")[0][0]
    b.terminate()
    b = connect(port, "app/%s@%s" % (long, p))
    check(q(b, "SELECT memoria_snapshot()") == [[p]], "the long branch's point")
    b.terminate()
    check(state(c, "SELECT memoria_branch(E'a\\x7f')") == "22023", "DEL in a name")
    c.terminate()


def review_g_r7(port):
    """G-R7: memoria_snapshot() after a branch's making names a point (it
    named the flush's consistency point over the head: `app@` it failed)."""
    c = connect(port, "app")
    q(c, "INSERT INTO gr2 VALUES (7)")
    q(c, "SELECT memoria_branch('gr7')")
    p = q(c, "SELECT memoria_snapshot()")[0][0]
    a = connect(port, "app@" + p)
    check(q(a, "SELECT count(*) FROM gr2") == q(c, "SELECT count(*) FROM gr2"), "the point reads the head's rows")
    # A branch's and a point's sessions are pg_stat_activity's (they were
    # not: no pid to cancel or terminate them by), no pg_database rows.
    b = connect(port, "app/gr7")
    bpid = q(b, "SELECT pg_backend_pid()")[0][0]
    names = [r[0] for r in q(c, "SELECT datname FROM pg_stat_activity WHERE pid = %s" % bpid)]
    check(names == ["app/gr7"], "a branch's session in pg_stat_activity: %s" % names)
    check(q(b, "SELECT count(*) FROM pg_stat_activity WHERE pid = pg_backend_pid()") == [["1"]], "itself")
    check(q(c, "SELECT count(*) FROM pg_database WHERE datname LIKE 'app/%' OR datname LIKE 'app@%'") == [["0"]],
          "no pg_database rows")
    q(c, "SELECT pg_terminate_backend(%s)" % bpid)
    a.terminate()
    q(c, "SELECT memoria_branch_delete('gr7')")
    # G-R9: after a deletion (an empty commit of main) the head is a point.
    p = q(c, "SELECT max(point) FROM memoria_log")[0][0]
    check(p == q(c, "SELECT memoria_snapshot()")[0][0], "the log's newest is the session's")
    a = connect(port, "app@" + p)
    a.terminate()
    c.terminate()


def review_g_r2(port):
    """G-R2: prepared statements go with a checkout, planned again on the
    branch (drivers prepare on their own: checkout was refused 55000); a
    branch's deletion waits for sessions ending (was 55006 just after a
    client's close)."""
    c = connect(port, "app")
    q(c, "CREATE TABLE gr2 (k int)")
    q(c, "INSERT INTO gr2 VALUES (1)")
    q(c, "SELECT memoria_branch('gr2b')")
    q(c, "CREATE TABLE gr2m (k int)")          # main's only
    b = connect(port, "app/gr2b")
    q(b, "INSERT INTO gr2 VALUES (2), (3)")
    b.terminate()
    q(c, "PREPARE cnt AS SELECT count(*) FROM gr2")
    q(c, "PREPARE onlym AS SELECT count(*) FROM gr2m")
    c.parse("SELECT count(*) FROM gr2", name="pcnt")
    c.sync()
    check(q(c, "EXECUTE cnt") == [["1"]], "main's count")
    q(c, "SELECT memoria_checkout('gr2b')")
    check(q(c, "EXECUTE cnt") == [["3"]], "PREPARE's statement on the branch")
    c.bind(name="pcnt")
    c.execute()
    res, err = c.sync()
    got = [r for r in res if r[1]]
    check(err is None and got and got[0][1] == [[b"3"]], "Parse's statement on the branch: %s %s" % (res, err and err.fields))
    check(state(c, "EXECUTE onlym") == "42P01", "a relation the branch has not")
    q(c, "SELECT memoria_checkout('main')")
    check(q(c, "EXECUTE onlym") == [["0"]], "back on main")
    # Deleted just after its last session's close.
    for i in range(5):
        q(c, "SELECT memoria_branch('gr2d%d')" % i)
        d = connect(port, "app/gr2d%d" % i)
        q(d, "SELECT 1")
        d.terminate()
        q(c, "SELECT memoria_branch_delete('gr2d%d')" % i)
    c.terminate()


def history(port):
    """BR3: a point's database by its ID or a time, read only; checkout to a
    point and back; the log."""
    c = connect(port, "app")
    q(c, "CREATE TABLE h (k int)")
    q(c, "INSERT INTO h VALUES (1)")
    p1 = q(c, "SELECT memoria_snapshot()")[0][0]
    t1 = q(c, "SELECT committed_at FROM memoria_points WHERE point = '%s'" % p1)[0][0]
    q(c, "INSERT INTO h VALUES (2)")
    check(q(c, "SELECT point FROM memoria_log LIMIT 1") == q(c, "SELECT memoria_snapshot()"), "the log's head")

    at = connect(port, "app@" + p1)
    check(q(at, "SELECT k FROM h") == [["1"]], "app@point reads the point")
    check(state(at, "INSERT INTO h VALUES (9)") == "25006", "a point is read only")
    check(q(at, "SELECT memoria_snapshot()") == [[p1]], "its snapshot is the point")
    at.terminate()
    by_time = connect(port, "app@" + t1)
    check(q(by_time, "SELECT k FROM h") == [["1"]], "app@time reads the point of that time")
    by_time.terminate()
    code, _ = connect_error(port, "app@1999-01-01")
    check(code == "22023", "no point before the history: %s" % code)

    q(c, "SELECT memoria_checkout('@%s')" % p1)
    check(q(c, "SELECT k FROM h") == [["1"]], "checked out a point")
    check(state(c, "INSERT INTO h VALUES (9)") == "25006", "the checked out point is read only")
    q(c, "SELECT memoria_checkout('main')")
    check(q(c, "SELECT k FROM h ORDER BY k") == [["1"], ["2"]], "back on main's head")
    c.terminate()


def retention(data):
    """BR-L5 with --history-retention: a point past it is gone."""
    s = Server("--data", data, "--store", "swmr", "--threads", "4", "--history-retention", "1")
    try:
        c = connect(s.port, "app")
        q(c, "CREATE TABLE r (k int)")
        q(c, "INSERT INTO r VALUES (1)")
        old = q(c, "SELECT memoria_snapshot()")[0][0]
        q(c, "INSERT INTO r VALUES (1)")
        base = q(c, "SELECT memoria_snapshot()")[0][0]
        q(c, "SELECT memoria_branch('kept', '%s')" % base)
        k = connect(s.port, "app/kept")
        q(k, "INSERT INTO r VALUES (-1)")
        q(c, "INSERT INTO r VALUES (2)")
        time.sleep(2.2)
        q(c, "INSERT INTO r VALUES (3)")
        q(c, "INSERT INTO r VALUES (4)")
        code, _ = connect_error(s.port, "app@" + old)
        check(code == "22023", "a point past the retention is gone: %s" % code)
        check(q(c, "SELECT count(*) FROM r") == [["5"]], "the rows stay")
        # G-R4: a branch's last commit is kept (removed, the branch had no
        # point and was not listed).
        listed = q(c, "SELECT name FROM memoria_branches ORDER BY name")
        check(["kept"] in listed, "the branch listed: %s" % listed)
        check(q(c, "SELECT count(*) FROM memoria_points WHERE branch = 'kept'") == [["1"]], "its last commit kept")
        check(q(k, "SELECT count(*) FROM r") == [["3"]], "its rows")
        made = q(c, "SELECT made_at FROM memoria_branches WHERE name = 'kept'")
        check(made == [[base]], "the point it was made at kept: %s, %s" % (made, base))
        k2 = connect(s.port, "app@" + base)
        check(q(k2, "SELECT count(*) FROM r") == [["2"]], "its rows read")
        k2.terminate()
        k.terminate()
        c.terminate()
    finally:
        s.stop()


def main():
    data = os.path.join(WORK, "data")
    shutil.rmtree(data, ignore_errors=True)
    os.makedirs(data)
    s = Server("--data", data, "--store", "swmr", "--threads", "4")
    try:
        c = connect(s.port, "postgres")
        q(c, "CREATE DATABASE app")
        c.terminate()
        branches_basics(s.port)
        two_writers(s.port)
        drop_with_branch_sessions(s.port)
        history(s.port)
        review_g_r1(s.port)
        review_g_r2(s.port)
        review_g_r6(s.port)
        review_g_r7(s.port)
    finally:
        s.stop()
    # Reopened: the branches and their rows kept.
    s = Server("--data", data, "--store", "swmr", "--threads", "4")
    try:
        g = connect(s.port, "app/g")
        check(q(g, "SELECT k FROM t ORDER BY k") == [["1"], ["3"], ["10"]], "g after a restart")
        g.terminate()
    finally:
        s.stop()
    retention(data)
    if _ns["failures"]:
        sys.exit("branches: %d failures" % len(_ns["failures"]))
    print("branches: ok")


main()
