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

# A stock driver's conformance test against msqld (docs/msql-design.md, M-e),
# and the same test against PostgreSQL (a temporary cluster, when its server
# is installed): the test's expectations are PostgreSQL's.
#
#   run.py MSQLD DRIVERS DRIVER WORKDIR
#
# DRIVER: psycopg, asyncpg, node-pg, pg-boss, pgjdbc. DRIVERS: the directory
# tests/drivers/setup.sh fills; without it (or without the driver's runtime)
# the test is skipped (exit 77). The test reads PGHOST, PGPORT, PGUSER,
# PGDATABASE and SERVER (msqld or postgresql).

import glob
import os
import shutil
import difflib
import signal
import socket
import subprocess
import sys

MSQLD, DRIVERS, DRIVER, WORK = sys.argv[1:5]
HERE = os.path.dirname(os.path.abspath(__file__))
SKIP = 77
DUMPS = {}


def command():
    if DRIVER in ("psycopg", "asyncpg"):
        py = os.path.join(DRIVERS, "python", "bin", "python")
        if not os.path.exists(py):
            return None
        return [py, "-I", os.path.join(HERE, DRIVER.replace("-", "_") + "_test.py")]
    if DRIVER == "node-pg":
        mods = os.path.join(DRIVERS, "node", "node_modules")
        if not os.path.isdir(os.path.join(mods, "pg")) or not shutil.which("node"):
            return None
        return ["node", os.path.join(HERE, "node_pg_test.js"), mods]
    if DRIVER == "pg-boss":   # docs/sql-pgboss-design.md, PB6
        mods = os.path.join(DRIVERS, "node", "node_modules")
        if not os.path.isdir(os.path.join(mods, "pg-boss")) or not shutil.which("node"):
            return None
        return ["node", os.path.join(HERE, "pg_boss_test.mjs"), mods]
    if DRIVER in ("pgjdbc", "pgjdbc-meta"):
        jar = os.path.join(DRIVERS, "java", "postgresql.jar")
        if not os.path.exists(jar) or not shutil.which("java"):
            return None
        main = "PgjdbcTest.java" if DRIVER == "pgjdbc" else "MetadataDump.java"
        return ["java", "-cp", jar, os.path.join(HERE, main)]
    raise SystemExit("unknown driver " + DRIVER)


def run(server, host, port, user, db):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    env.update(PGHOST=host, PGPORT=str(port), PGUSER=user, PGDATABASE=db, SERVER=server, HOME=WORK)
    r = subprocess.run(command(), env=env, capture_output=True, text=True, timeout=600)
    sys.stderr.write(r.stderr)
    if DRIVER == "pgjdbc-meta":
        # The dump, compared at the end (docs/sql-pg-compat-design.md, P-e).
        DUMPS[server] = r.stdout
        with open(os.path.join(WORK, "meta-%s.txt" % server), "w") as f:
            f.write(r.stdout)
        return r.returncode == 0
    sys.stdout.write("---- %s against %s\n%s" % (DRIVER, server, r.stdout))
    return r.returncode == 0


def against_msqld(store=None):
    cmd = [MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0"]
    if store:
        # PB6: pg-boss on a file's store too (OLTP, SWMR), a new file each run.
        db = os.path.join(WORK, "app-%s.mdb" % store)
        if os.path.exists(db):
            os.remove(db)
        cmd += ["--db", db, "--store", store]
    elif DRIVER == "pgjdbc-meta":
        # A database named as PostgreSQL's: the dumps name it (TABLE_CAT).
        db = os.path.join(WORK, "app.mdb")
        if os.path.exists(db):
            os.remove(db)
        cmd += ["--db", db]
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        port = p.stdout.readline().split("127.0.0.1:")[1].split(",")[0]
        return run("msqld" + (" (%s)" % store if store else ""), "127.0.0.1", port, "tester", "app")
    finally:
        p.send_signal(signal.SIGTERM)
        p.wait(timeout=30)


def against_postgresql():
    bins = sorted(glob.glob("/usr/lib/postgresql/*/bin"))
    if not bins or not os.path.exists(os.path.join(bins[-1], "initdb")):
        print("no PostgreSQL server here: the test against it skipped")
        return True
    pgbin = bins[-1]
    data, sock = os.path.join(WORK, "pgdata"), os.path.join(WORK, "pgsock")
    shutil.rmtree(data, ignore_errors=True)
    os.makedirs(sock, exist_ok=True)
    subprocess.run([os.path.join(pgbin, "initdb"), "-D", data, "-U", "postgres", "-A", "trust", "--locale=C", "-E", "UTF8"],
                   check=True, capture_output=True)
    # A free port: the tests run side by side, and a fixed one may be any
    # other test's ephemeral port under ctest -j. Taken between the probe and
    # the server's bind: tried again.
    for attempt in range(5):
        with socket.socket() as probe:
            probe.bind(("127.0.0.1", 0))
            port = probe.getsockname()[1]
        started = subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", data, "-l", os.path.join(WORK, "pg.log"), "-w", "-o",
                                  "-k %s -p %d -c listen_addresses='127.0.0.1' -c TimeZone=UTC -c DateStyle=ISO,MDY" % (sock, port),
                                  "start"], capture_output=True)
        if started.returncode == 0:
            break
    else:
        print("PostgreSQL did not start: %s" % started.stderr.decode(errors="replace"))
        return False
    try:
        subprocess.run([os.path.join(pgbin, "createdb"), "-h", sock, "-p", str(port), "-U", "postgres", "app"], check=True)
        return run("postgresql", "127.0.0.1", port, "postgres", "app")
    finally:
        subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", data, "-m", "immediate", "stop"], capture_output=True)
        shutil.rmtree(data, ignore_errors=True)


if command() is None:
    print("%s is not set up (tests/drivers/setup.sh %s): skipped" % (DRIVER, DRIVERS))
    sys.exit(SKIP)
os.makedirs(WORK, exist_ok=True)
ok = against_postgresql()
ok = against_msqld() and ok
if DRIVER == "pg-boss":
    for store in ("oltp", "swmr"):
        ok = against_msqld(store) and ok
if DRIVER == "pgjdbc-meta" and ok and "postgresql" in DUMPS:
    diff = list(difflib.unified_diff(DUMPS["postgresql"].splitlines(), DUMPS["msqld"].splitlines(), "postgresql", "msqld",
                                     lineterm=""))
    if diff:
        print("DatabaseMetaData differs (%s):" % WORK)
        print("\n".join(diff))
        ok = False
    else:
        print("DatabaseMetaData the same from PostgreSQL and msqld (%d lines)" % len(DUMPS["msqld"].splitlines()))
sys.exit(0 if ok else 1)
