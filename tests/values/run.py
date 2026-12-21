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

# V4, values through every client (docs/sql-testing-plan.md). Each client
# writes matrix.tsv's values and reads them back (values.py, values.js,
# Values.java, a psql script); a remote client's lines against msqld are
# compared with its lines against PostgreSQL, an embedded one's with its stock
# driver's against PostgreSQL. A difference not listed in expected.txt fails.
#
#   run.py MSQLD BUILD WORK [--report FILE] [--only CLIENT,...]
#
# BUILD: the build directory (drivers/ from tests/drivers/setup.sh, bindings/,
# lib/libmsql.so, dsl-engine/msql). A client whose runtime is missing is
# skipped; without PostgreSQL's server the test is skipped (exit 77).

import argparse
import glob
import os
import shutil
import signal
import socket
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
SKIP = 77

ap = argparse.ArgumentParser()
ap.add_argument("msqld")
ap.add_argument("build")
ap.add_argument("work")
ap.add_argument("--report")
ap.add_argument("--only")
ARGS = ap.parse_args()
ARGS.build, ARGS.work, ARGS.msqld = (os.path.abspath(p) for p in (ARGS.build, ARGS.work, ARGS.msqld))
MATRIX = os.path.join(HERE, "matrix.tsv")
DRIVERS = os.path.join(ARGS.build, "drivers")
PY = os.path.join(DRIVERS, "python", "bin", "python")
NODE_MODULES = os.path.join(DRIVERS, "node", "node_modules")
JAR = os.path.join(DRIVERS, "java", "postgresql.jar")


def py(backend):
    return [PY, "-I", os.path.join(HERE, "values.py"), backend, MATRIX] if os.path.exists(PY) else None


def node(backend):
    if not os.path.isdir(os.path.join(NODE_MODULES, "pg")) or not shutil.which("node"):
        return None
    return ["node", os.path.join(HERE, "values.js"), backend, MATRIX, NODE_MODULES, os.path.join(ARGS.build, "bindings", "node")]


def java(backend):
    if not os.path.exists(JAR) or not shutil.which("java"):
        return None
    cp = os.pathsep.join([os.path.join(ARGS.build, "bindings", "java", "memoria-sql.jar"), JAR])
    return ["java", "--enable-native-access=ALL-UNNAMED", "-cp", cp, os.path.join(HERE, "Values.java"), backend, MATRIX]


def script(client):
    exe = shutil.which("psql") if client == "psql" else os.path.join(ARGS.build, "dsl-engine", "msql")
    if not exe or not os.path.exists(exe):
        return None
    path = os.path.join(ARGS.work, "values.sql")
    return [sys.executable, "-I", os.path.join(HERE, "values_sql.py"), exe, MATRIX, path]


# name: (command, remote, the oracle: a client's run against PostgreSQL)
CLIENTS = {
    "psycopg-text": (py("psycopg-text"), True, None),
    "psycopg-binary": (py("psycopg-binary"), True, None),
    "psycopg-raw": (py("psycopg-raw"), True, None),
    "asyncpg": (py("asyncpg"), True, None),
    "python-package": (py("package"), False, "psycopg-text"),
    "capi": (py("capi"), False, "psycopg-raw"),
    "node-pg": (node("pg"), True, None),
    "node-package": (node("package"), False, "node-pg"),
    "pgjdbc": (java("pgjdbc"), True, None),
    "java-package": (java("package"), False, "pgjdbc"),
    "psql": (script("psql"), True, None),
    "msql": (script("msql"), True, "psql"),
    "msql-embedded": (script("msql"), False, "psql"),
}


def env_for(server):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    env.update(HOME=ARGS.work, TZ="UTC", MEMORIA_PY=os.path.join(ARGS.build, "bindings", "python"),
               MSQL_LIB=os.path.join(ARGS.build, "lib", "libmsql.so"))
    if server:
        env.update(PGHOST=server[0], PGPORT=str(server[1]), PGUSER=server[2], PGDATABASE=server[3])
    return env


def run(name, cmd, server):
    r = subprocess.run(cmd, env=env_for(server), capture_output=True, text=True, timeout=900)
    where = server[4] if server else "embedded"
    with open(os.path.join(ARGS.work, "%s-%s.out" % (name, where)), "w") as f:
        f.write(r.stdout)
    if r.returncode != 0:
        print("%s (%s): exit %d\n%s" % (name, where, r.returncode, r.stderr[-2000:]))
    return r.stdout


class PostgreSQL:
    def __init__(self):
        bins = sorted(glob.glob("/usr/lib/postgresql/*/bin"))
        if not bins or not os.path.exists(os.path.join(bins[-1], "initdb")):
            print("no PostgreSQL server here: skipped")
            sys.exit(SKIP)
        self.bin = bins[-1]
        self.data, self.sock = os.path.join(ARGS.work, "pgdata"), os.path.join(ARGS.work, "pgsock")
        shutil.rmtree(self.data, ignore_errors=True)
        os.makedirs(self.sock, exist_ok=True)
        subprocess.run([os.path.join(self.bin, "initdb"), "-D", self.data, "-U", "postgres", "-A", "trust", "--locale=C", "-E",
                        "UTF8"], check=True, capture_output=True)
        for attempt in range(5):
            with socket.socket() as probe:
                probe.bind(("127.0.0.1", 0))
                self.port = probe.getsockname()[1]
            started = subprocess.run([os.path.join(self.bin, "pg_ctl"), "-D", self.data, "-l", os.path.join(ARGS.work, "pg.log"),
                                      "-w", "-o", "-k %s -p %d -c listen_addresses='127.0.0.1' -c TimeZone=UTC -c DateStyle=ISO,MDY"
                                      % (self.sock, self.port), "start"], capture_output=True)
            if started.returncode == 0:
                return
        raise SystemExit("PostgreSQL did not start: %s" % started.stderr.decode(errors="replace"))

    def database(self, name):
        db = name.replace("-", "_")
        subprocess.run([os.path.join(self.bin, "createdb"), "-h", self.sock, "-p", str(self.port), "-U", "postgres", db], check=True)
        return ("127.0.0.1", self.port, "postgres", db, "postgresql")

    def stop(self):
        subprocess.run([os.path.join(self.bin, "pg_ctl"), "-D", self.data, "-m", "immediate", "stop"], capture_output=True)
        shutil.rmtree(self.data, ignore_errors=True)


def against_msqld(name, cmd):
    p = subprocess.Popen([ARGS.msqld, "--superuser-for-unknown", "--listen", "127.0.0.1:0"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        port = p.stdout.readline().split("127.0.0.1:")[1].split(",")[0]
        return run(name, cmd, ("127.0.0.1", port, "tester", "app", "msqld"))
    finally:
        p.send_signal(signal.SIGTERM)
        p.wait(timeout=30)


def lines(text):
    """{key: value} of 'key: value' lines, in order; '#'-led keys are the values'."""
    out = {}
    for ln in text.splitlines():
        if ": " in ln:
            k, v = ln.split(": ", 1)
            out[k] = v
    return out


def differences(base, got):
    out = []
    for k in list(base) + [k for k in got if k not in base]:
        a, b = base.get(k, "<none>"), got.get(k, "<none>")
        if a != b:
            out.append((k, a, b))
    return out


def expected():
    known = set()
    path = os.path.join(HERE, "expected.txt")
    if os.path.exists(path):
        for ln in open(path, encoding="utf-8"):
            ln = ln.split("  --")[0].rstrip()
            if ln and not ln.startswith("#"):
                known.add(ln)
    return known


def main():
    os.makedirs(ARGS.work, exist_ok=True)
    only = set(ARGS.only.split(",")) if ARGS.only else None
    pg = PostgreSQL()
    outs = {}
    report = ["# V4: values through every client", "",
              "Lines of a client against msqld (or embedded) that differ from PostgreSQL's (the oracle's).", ""]
    known, seen, ran, ok = expected(), set(), set(), True
    try:
        for name, (cmd, remote, oracle) in CLIENTS.items():
            if only and name not in only:
                continue
            if cmd is None:
                print("%s: not set up, skipped" % name)
                continue
            base_name = oracle or name
            if (base_name, "postgresql") not in outs:
                base_cmd = CLIENTS[base_name][0]
                outs[(base_name, "postgresql")] = lines(run(base_name, base_cmd, pg.database(base_name)))
            if remote:
                got = lines(against_msqld(name, cmd + (["remote"] if name == "msql" else [])))
            else:
                got = lines(run(name, cmd + (["embedded"] if name == "msql-embedded" else []), None))
            base = outs[(base_name, "postgresql")]
            ran.add(name)
            diff = differences(base, got)
            new = [d for d in diff if "%s %s" % (name, d[0]) not in known]
            seen.update("%s %s" % (name, d[0]) for d in diff)
            print("%-15s %4d lines, %3d differ, %3d new" % (name, len(base), len(diff), len(new)))
            if new or not got or not base:
                ok = False
            report += ["## %s (against %s on PostgreSQL)" % (name, base_name), ""]
            if diff:
                report += ["| key | PostgreSQL | Memoria |", "|---|---|---|"]
                report += ["| %s%s | `%s` | `%s` |" % ("**new** " if d in new else "", d[0], d[1].replace("|", "\\|"),
                                                       d[2].replace("|", "\\|")) for d in diff]
            else:
                report.append("the same")
            report.append("")
    finally:
        pg.stop()
    stale = sorted(k for k in known if k not in seen and k.split(" ")[0] in ran)
    if stale:
        print("listed in expected.txt, now the same (remove them):\n  " + "\n  ".join(stale))
        ok = False
    if ARGS.report:
        with open(ARGS.report, "w") as f:
            f.write("\n".join(report) + "\n")
    sys.exit(0 if ok else 1)


main()
