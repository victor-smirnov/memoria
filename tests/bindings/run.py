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

# A language package's test (docs/sql-capi-design.md, F5): one scenario run
# embedded in memory, embedded in a file, and remote through the stock driver
# against msqld and against PostgreSQL (a temporary cluster, when its server is
# installed). The outputs must be the same; a line starting with '#' is the
# mode's own and not compared.
#
#   run.py LANG MSQLD DRIVERS PACKAGE WORKDIR
#
# LANG: python, node, java. PACKAGE: the package's build directory. The test
# gets its mode as its first argument (memory, file:PATH, remote) and the
# server's address in PGHOST, PGPORT, PGUSER, PGDATABASE.

import difflib
import glob
import os
import shutil
import signal
import socket
import subprocess
import sys

LANG, MSQLD, DRIVERS, PACKAGE, WORK = sys.argv[1:6]
HERE = os.path.dirname(os.path.abspath(__file__))
SKIP = 77


def command(mode):
    if LANG == "python":
        py = os.path.join(DRIVERS, "python", "bin", "python")
        if not os.path.exists(py):
            return None
        return [py, "-I", os.path.join(HERE, "python_test.py"), PACKAGE, mode]
    if LANG == "node":
        mods = os.path.join(DRIVERS, "node", "node_modules")
        if not os.path.isdir(os.path.join(mods, "pg")) or not shutil.which("node"):
            return None
        return ["node", os.path.join(HERE, "node_test.js"), PACKAGE, mods, mode]
    if LANG == "java":
        jar = os.path.join(DRIVERS, "java", "postgresql.jar")
        if not os.path.exists(jar) or not shutil.which("java"):
            return None
        cp = os.pathsep.join([os.path.join(PACKAGE, "memoria-sql.jar"), jar])
        return ["java", "--enable-native-access=ALL-UNNAMED", "-cp", cp, os.path.join(HERE, "BindingTest.java"), mode]
    raise SystemExit("unknown language " + LANG)


def run(mode, env_extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    env.update(HOME=WORK, TZ="UTC")
    env.update(env_extra or {})
    r = subprocess.run(command(mode), env=env, capture_output=True, text=True, timeout=600)
    sys.stdout.write("---- %s %s: exit %d\n" % (LANG, mode, r.returncode))
    if r.returncode != 0:
        sys.stdout.write(r.stdout)
    sys.stdout.write(r.stderr)
    return r.returncode == 0, r.stdout


def remote_env(host, port, user, db):
    return dict(PGHOST=host, PGPORT=str(port), PGUSER=user, PGDATABASE=db)


def against_msqld():
    p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        port = p.stdout.readline().split("127.0.0.1:")[1].split(",")[0]
        return run("remote", remote_env("127.0.0.1", port, "tester", "app"))
    finally:
        p.send_signal(signal.SIGTERM)
        p.wait(timeout=30)


def against_postgresql():
    bins = sorted(glob.glob("/usr/lib/postgresql/*/bin"))
    if not bins or not os.path.exists(os.path.join(bins[-1], "initdb")):
        return None
    pgbin = bins[-1]
    data, sock = os.path.join(WORK, "pgdata"), os.path.join(WORK, "pgsock")
    shutil.rmtree(data, ignore_errors=True)
    os.makedirs(sock, exist_ok=True)
    subprocess.run([os.path.join(pgbin, "initdb"), "-D", data, "-U", "postgres", "-A", "trust", "--locale=C", "-E", "UTF8"],
                   check=True, capture_output=True)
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
        return False, ""
    try:
        subprocess.run([os.path.join(pgbin, "createdb"), "-h", sock, "-p", str(port), "-U", "postgres", "app"], check=True)
        return run("remote", remote_env("127.0.0.1", port, "postgres", "app"))
    finally:
        subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", data, "-m", "immediate", "stop"], capture_output=True)
        shutil.rmtree(data, ignore_errors=True)


def compared(text):
    return [l for l in text.splitlines() if not l.startswith("#")]


if command("memory") is None:
    print("%s's stock driver is not set up (tests/drivers/setup.sh %s): skipped" % (LANG, DRIVERS))
    sys.exit(SKIP)
os.makedirs(WORK, exist_ok=True)
outputs = {}
ok = True
db = os.path.join(WORK, "test.mdb")
if os.path.exists(db):
    os.remove(db)
for name, result in (("memory", run("memory")), ("file", run("file:" + db)), ("msqld", against_msqld()),
                     ("postgresql", against_postgresql())):
    if result is None:
        print("no PostgreSQL server here: the run against it skipped")
        continue
    ok = result[0] and ok
    outputs[name] = result[1]
    with open(os.path.join(WORK, "%s.out" % name), "w") as f:
        f.write(result[1])
base = compared(outputs["memory"])
for name, out in outputs.items():
    if name == "memory":
        continue
    diff = list(difflib.unified_diff(base, compared(out), "memory", name, lineterm=""))
    if diff:
        print("%s differs from the embedded run (%s):" % (name, WORK))
        print("\n".join(diff))
        ok = False
print("%s: %d lines the same in %s" % (LANG, len(base), ", ".join(outputs)) if ok else "%s: FAILED" % LANG)
sys.exit(0 if ok else 1)
