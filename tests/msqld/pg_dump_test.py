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

# PostgreSQL's pg_dump, pg_restore and pg_dumpall against msqld
# (docs/sql-pg-dump-design.md, 3). Each pg_dump of major 17 or later here (on
# PATH, under /usr/lib/postgresql/*/bin) dumps the database SCHEMA made. The
# dump, plain and custom, is restored into a new database (psql with
# ON_ERROR_STOP, pg_restore --exit-on-error); the new database's dump is the
# same, and so are its rows. The newest pg_dumpall's output restored into
# a new msqld gives each database's dump again. Then the other way: with a
# PostgreSQL server here, SCHEMA's database in a temporary cluster, dumped by
# the newest pg_dump and restored into msqld, has the same objects and rows.
# Exit 77: no such pg_dump.
#
#   pg_dump_test.py MSQLD WORKDIR SCHEMA

import glob
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile

msqld, work, schema = sys.argv[1:4]
shutil.rmtree(work, ignore_errors=True)   # a run starts from new directories
os.makedirs(work)

def tools():
    """The bin directories of pg_dump 17 or later, newest first."""
    dirs = []
    if shutil.which("pg_dump"):
        dirs.append(os.path.dirname(os.path.realpath(shutil.which("pg_dump"))))
    dirs += sorted(glob.glob("/usr/lib/postgresql/*/bin"))
    found = {}
    for d in dirs:
        exe = os.path.join(d, "pg_dump")
        if not all(os.access(os.path.join(d, t), os.X_OK) for t in ("pg_dump", "pg_restore", "pg_dumpall", "psql")):
            continue
        r = subprocess.run([exe, "--version"], capture_output=True, text=True)
        m = re.search(r"(\d+)\.", r.stdout)
        if m and int(m.group(1)) >= 17:
            found.setdefault(int(m.group(1)), d)
    return [found[v] for v in sorted(found, reverse=True)]

bins = tools()
if not bins:
    print("skipped: no pg_dump of major 17 or later")
    sys.exit(77)

env = dict(os.environ, PGPASSWORD="", PGSSLMODE="disable", PGCONNECT_TIMEOUT="10", PGUSER="postgres")
for k in ("PGSERVICE", "PGDATABASE", "PGHOST", "PGPORT"):
    env.pop(k, None)

def start(data):
    os.makedirs(data, exist_ok=True)
    p = subprocess.Popen([msqld, "--data", data, "--superuser-for-unknown", "--listen", "127.0.0.1:0"],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    line = p.stdout.readline()
    return p, line.split("127.0.0.1:")[1].split(",")[0].strip()

def stop(p):
    p.send_signal(signal.SIGTERM)
    p.wait(timeout=60)

def run(args, **kw):
    r = subprocess.run(args, capture_output=True, text=True, env=env, timeout=300, **kw)
    if r.returncode:
        sys.exit(f"FAIL: {' '.join(args)}: exit {r.returncode}\n{r.stderr[-3000:]}")
    return r.stdout

def tool(d, name, port, *args, **kw):
    return run([os.path.join(d, name), "-h", "127.0.0.1", "-p", port, *args], **kw)

def body(dump):
    """A dump without its \\restrict lines (a random key each run)."""
    return [l for l in dump.splitlines() if not l.startswith(("\\restrict", "\\unrestrict"))]

def compare(what, want, got):
    if body(want) != body(got):
        import difflib
        sys.exit(f"FAIL: {what}\n" + "\n".join(difflib.unified_diff(body(want), body(got), "source", "restored", lineterm="", n=2)))

# Every table's rows as text, in key order (the rows, not only their dump).
ROWS = " UNION ALL ".join(f"SELECT '{t}', (SELECT string_agg(r::text, ';' ORDER BY r.{k}) FROM {t} r)"
                          for t, k in (("app.dept", "id"), ("app.emp", "id"), ("app.shapes", "id"), ("app.events", "id"),
                                       ("app.mv", "dept_id")))

def rows(d, port, db):
    return tool(d, "psql", port, "-X", "-A", "-t", "-d", db, "-c", ROWS)

# What a restore made, as names (PostgreSQL's dump into msqld: the two dumps
# spell expressions differently, so they are compared by their objects).
OBJECTS = """
SELECT 'rel', c.relname || ':' || c.relkind::text FROM pg_class c WHERE c.relnamespace = 'app'::regnamespace
UNION ALL SELECT 'con', conrelid::regclass::text || '.' || conname || ':' || contype::text FROM pg_constraint
  WHERE connamespace = 'app'::regnamespace AND contype IN ('p', 'u', 'f', 'c')
UNION ALL SELECT 'fn', proname || '(' || pg_get_function_identity_arguments(oid) || '):' || prokind::text FROM pg_proc
  WHERE pronamespace = 'app'::regnamespace   -- not a range type's constructors (msqld lists none)
    AND NOT EXISTS (SELECT 1 FROM pg_type t WHERE t.typname = proname AND t.typnamespace = pronamespace AND t.typtype IN ('r', 'm'))
UNION ALL SELECT 'type', t.typname || ':' || t.typtype::text FROM pg_type t LEFT JOIN pg_class c ON c.oid = t.typrelid
  WHERE t.typnamespace IN ('app'::regnamespace, 'public'::regnamespace) AND t.typtype IN ('e', 'd', 'r', 'c')
    AND (t.typrelid = 0 OR c.relkind = 'c')
UNION ALL SELECT 'trigger', tgrelid::regclass::text || '.' || tgname FROM pg_trigger WHERE NOT tgisinternal
UNION ALL SELECT 'policy', tablename || '.' || policyname || ':' || qual FROM pg_policies
UNION ALL SELECT 'index', indexname || ':' || indexdef FROM pg_indexes WHERE schemaname = 'app'
UNION ALL SELECT 'ext', extname FROM pg_extension WHERE extname <> 'plpgsql'
UNION ALL SELECT 'comment', coalesce(obj_description('app.emp'::regclass, 'pg_class'), '-') || '/'
  || coalesce(col_description('app.emp'::regclass, 3), '-')
UNION ALL SELECT 'grant', has_table_privilege('reader', 'app.emp', 'SELECT')::text || '/'
  || has_table_privilege('reader', 'app.dept', 'SELECT')::text
UNION ALL SELECT 'seq', (SELECT last_value FROM app.ticket)::text || '/' || (SELECT last_value FROM app.emp_id_seq)::text
ORDER BY 1, 2
"""

def objects(d, port, db, host="127.0.0.1"):
    return run([os.path.join(d, "psql"), "-h", host, "-p", port, "-X", "-A", "-t", "-d", db, "-c", OBJECTS])

def server_bin(newest_dump):
    """The newest PostgreSQL server a pg_dump found dumps (initdb, pg_ctl, postgres)."""
    best = None
    for d in glob.glob("/usr/lib/postgresql/*/bin"):
        if not all(os.access(os.path.join(d, t), os.X_OK) for t in ("initdb", "pg_ctl", "postgres")):
            continue
        v = int(d.split("/")[-2]) if d.split("/")[-2].isdigit() else 0
        if 0 < v <= newest_dump and (best is None or v > best[0]):
            best = (v, d)
    return best[1] if best else None

def major(d):
    m = re.search(r"(\d+)\.", run([os.path.join(d, "pg_dump"), "--version"]))
    return int(m.group(1))

def from_postgresql(newest, port):
    """PostgreSQL's database dumped by its pg_dump, restored into msqld:
    the same objects and rows. Skipped without a PostgreSQL server."""
    srv = server_bin(major(newest))
    if not srv:
        print("PostgreSQL to msqld: skipped (no PostgreSQL server)")
        return
    data = os.path.join(work, "pg")
    sock = tempfile.mkdtemp(prefix="pgdump-")   # short: a socket's path has a limit
    pg_port = str(40000 + os.getpid() % 20000)
    run([os.path.join(srv, "initdb"), "-D", data, "-U", "postgres", "-A", "trust", "--locale=C", "-E", "UTF8"])
    run([os.path.join(srv, "pg_ctl"), "-D", data, "-l", os.path.join(work, "pg.log"), "-w", "-o",
         f"-k {sock} -p {pg_port} -c listen_addresses='' -c fsync=off", "start"])
    try:
        pg = lambda *a, **kw: run([os.path.join(newest, a[0]), "-h", sock, "-p", pg_port, *a[1:]], **kw)
        pg("psql", "-X", "-q", "-d", "postgres", "-c", "CREATE DATABASE src")
        pg("psql", "-X", "-q", "-v", "ON_ERROR_STOP=1", "-d", "src", "-f", schema)
        want_rows = pg("psql", "-X", "-A", "-t", "-d", "src", "-c", ROWS)
        want_objects = objects(newest, pg_port, "src", sock)
        # Plain, by psql; custom, by pg_restore. msqld has the role `reader`
        # already (the schema's, cluster-wide).
        src = pg("pg_dump", "-d", "src")
        arch = os.path.join(work, "from_pg.dump")
        pg("pg_dump", "-Fc", "-f", arch, "-d", "src")
        tool(newest, "psql", port, "-X", "-q", "-d", "postgres", "-c", "CREATE DATABASE from_pg_plain")
        tool(newest, "psql", port, "-X", "-q", "-v", "ON_ERROR_STOP=1", "-d", "from_pg_plain", input=src)
        tool(newest, "psql", port, "-X", "-q", "-d", "postgres", "-c", "CREATE DATABASE from_pg_custom")
        tool(newest, "pg_restore", port, "--exit-on-error", "-d", "from_pg_custom", arch)
        for db in ("from_pg_plain", "from_pg_custom"):
            if rows(newest, port, db) != want_rows:
                sys.exit(f"FAIL: PostgreSQL to msqld, {db}: the rows differ")
            compare(f"PostgreSQL to msqld, {db}: the objects", want_objects, objects(newest, port, db))
    finally:
        subprocess.run([os.path.join(srv, "pg_ctl"), "-D", data, "-m", "immediate", "stop"], capture_output=True, env=env)
        shutil.rmtree(sock, ignore_errors=True)
    print(f"PostgreSQL {os.path.basename(os.path.dirname(srv))} to msqld: ok")

p, port = start(os.path.join(work, "data"))
try:
    newest = bins[0]
    tool(newest, "psql", port, "-X", "-q", "-v", "ON_ERROR_STOP=1", "-d", "postgres", "-f", schema)
    want_rows = rows(newest, port, "postgres")
    for d in bins:
        v = os.path.basename(os.path.dirname(d))
        src = tool(d, "pg_dump", port, "-d", "postgres")
        # Plain: psql restores it into a new database.
        tool(d, "psql", port, "-X", "-q", "-d", "postgres", "-c", f"CREATE DATABASE plain_{v}")
        tool(d, "psql", port, "-X", "-q", "-v", "ON_ERROR_STOP=1", "-d", f"plain_{v}", input=src)
        compare(f"pg_dump {v}, plain", src, tool(d, "pg_dump", port, "-d", f"plain_{v}"))
        if rows(d, port, f"plain_{v}") != want_rows:
            sys.exit(f"FAIL: pg_dump {v}, plain: the rows differ")
        # Custom: pg_restore.
        arch = os.path.join(work, f"custom_{v}.dump")
        tool(d, "pg_dump", port, "-Fc", "-f", arch, "-d", "postgres")
        tool(d, "psql", port, "-X", "-q", "-d", "postgres", "-c", f"CREATE DATABASE custom_{v}")
        tool(d, "pg_restore", port, "--exit-on-error", "-d", f"custom_{v}", arch)
        compare(f"pg_dump {v}, custom", src, tool(d, "pg_dump", port, "-d", f"custom_{v}"))
        print(f"pg_dump {v}: ok")
    # pg_dumpall into a new msqld: each database's dump again. The two
    # statements on the login superuser fail as on PostgreSQL's (it exists).
    all_sql = tool(newest, "pg_dumpall", port)
    q, port2 = start(os.path.join(work, "data2"))
    try:
        r = subprocess.run([os.path.join(newest, "psql"), "-X", "-q", "-h", "127.0.0.1", "-p", port2, "-d", "postgres"],
                           input=all_sql, capture_output=True, text=True, env=env, timeout=300)
        errors = [l for l in r.stderr.splitlines() if "ERROR" in l]
        if len(errors) > 2 or any("postgres" not in l for l in errors):
            sys.exit("FAIL: pg_dumpall's restore:\n" + "\n".join(errors))
        dbs = tool(newest, "psql", port, "-X", "-A", "-t", "-d", "postgres", "-c",
                   "SELECT datname FROM pg_database WHERE datallowconn ORDER BY 1").split()
        for db in dbs:
            compare(f"pg_dumpall, {db}", tool(newest, "pg_dump", port, "-d", db), tool(newest, "pg_dump", port2, "-d", db))
    finally:
        stop(q)
    print("pg_dumpall: ok")
    from_postgresql(newest, port)
finally:
    stop(p)
print("ok")
