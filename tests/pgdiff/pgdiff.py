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

# The differential harness (docs/sql-testing-plan.md, V1): psql runs a .sql
# file against msqld and against a temporary PostgreSQL cluster; both
# transcripts are split by statement and compared.
#
#   pgdiff.py [--msqld PATH] [--psql PATH] [--pgbin DIR] [--expect DIR]
#             [--report FILE] [--show N] [--setup FILE] [--safe] FILE...
#
# Each FILE runs in a new database on each side (msqld in memory; a database
# of its own in the cluster). A unit is a statement, or a line of psql's
# meta-command; each is run after an \echo marker, so the transcripts split
# where the input does. A unit is:
#   equal      the same output on both sides (a result's rows in any order
#              when the statement has no ORDER BY);
#   refused    Memoria answers with an error PostgreSQL does not give, of a
#              missing feature (syntax, an unknown function, type or
#              operator, "not supported");
#   different  anything else.
# An input runs in C databases (PostgreSQL's initdb --locale=C, msqld --locale C);
# "-- pgdiff: locale C.UTF-8" in its first five lines: in C.UTF-8 ones (L1).
# --expect DIR: DIR/<file's name>.diffs lists the units known to differ (their
# numbers, a line each, "#" comments); a unit that differs and is not listed,
# or is listed and is now equal, fails the run (ctest's mode). Without it the
# run reports and exits 0.
# --setup FILE: its statements run before each FILE's, on both sides, not
# compared (a corpus's tables: regress_setup.py).
# --safe: for a corpus not written here (PostgreSQL's regression tests): psql's
# meta-commands that reach files, programs or other connections are dropped
# (only SAFE_META run), and PostgreSQL runs them as a role that is not a
# superuser (no COPY ... PROGRAM, no server files, no C functions); msqld sees
# the same user.

import argparse
import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, "..", ".."))
MARK = "@@pgdiff"

# ---- splitting a psql script


def split_units(text):
    """The script's units: (line, text) of each statement or meta-command line,
    as psql's lexer splits them (quotes, identifiers, comments, dollar quotes)."""
    units = []
    buf = []
    start = None
    i, n, line = 0, len(text), 1
    depth = 0           # parentheses: psql ends a statement at a ';' outside them only
    at_line_start = True

    def flush():
        nonlocal buf, start
        s = "".join(buf).strip()
        if s:
            units.append((start, s))
        buf = []
        start = None

    while i < n:
        c = text[i]
        if at_line_start and not "".join(buf).strip():
            # A meta-command: a line whose first non-blank is a backslash,
            # outside a statement.
            j = i
            while j < n and text[j] in " \t":
                j += 1
            if j < n and text[j] == "\\":
                k = text.find("\n", j)
                k = n if k < 0 else k
                flush()
                units.append((line, text[j:k].strip()))
                i = k + 1
                line += 1
                continue
        if c == "\n":
            buf.append(c)
            line += 1
            i += 1
            at_line_start = True
            continue
        at_line_start = False
        if start is None and not c.isspace():
            start = line
        if c == "-" and text.startswith("--", i):
            k = text.find("\n", i)
            k = n if k < 0 else k
            if "".join(buf).strip():
                buf.append(text[i:k])
            elif start is not None and not "".join(buf).strip():
                start = None
            i = k
            continue
        if c == "/" and text.startswith("/*", i):
            d, j = 0, i
            while j < n:
                if text.startswith("/*", j):
                    d += 1
                    j += 2
                elif text.startswith("*/", j):
                    d -= 1
                    j += 2
                    if d == 0:
                        break
                else:
                    if text[j] == "\n":
                        line += 1
                    j += 1
            buf.append(text[i:j])
            i = j
            continue
        if c in "'\"":
            # E'...' takes backslash escapes.
            esc = c == "'" and i > 0 and text[i - 1] in "eE" and (i < 2 or not (text[i - 2].isalnum() or text[i - 2] == "_"))
            j = i + 1
            while j < n:
                if esc and text[j] == "\\":
                    j += 2
                    continue
                if text[j] == c:
                    if j + 1 < n and text[j + 1] == c:
                        j += 2
                        continue
                    break
                if text[j] == "\n":
                    line += 1
                j += 1
            buf.append(text[i:j + 1])
            i = j + 1
            continue
        if c == "$":
            m = re.match(r"\$([A-Za-z_][A-Za-z_0-9]*)?\$", text[i:])
            if m and not (i > 0 and (text[i - 1].isalnum() or text[i - 1] == "_")):
                tag = m.group(0)
                j = text.find(tag, i + len(tag))
                j = n if j < 0 else j + len(tag)
                line += text.count("\n", i, j)
                buf.append(text[i:j])
                i = j
                continue
        if c == "(":
            depth += 1
        elif c == ")":
            depth = max(0, depth - 1)
        if c == ";" and depth == 0:
            buf.append(c)
            i += 1
            # psql runs the statement here; a meta-command may follow on the line
            # (\gset, \gx): it belongs to the statement.
            k = text.find("\n", i)
            k = n if k < 0 else k
            rest = text[i:k]
            if rest.strip().startswith("\\"):
                buf.append(rest)
                i = k
            flush()
            # COPY ... FROM stdin: psql reads its data from the script, the lines
            # after the statement's up to "\." (docs/sql-copy-design.md).
            if units and re.match(r"(?is)^\s*copy\b.*\bfrom\s+stdin\b", units[-1][1]):
                j = text.find("\n", i)
                j = n if j < 0 else j + 1
                data = []
                while j < n:
                    e = text.find("\n", j)
                    e = n if e < 0 else e
                    ln = text[j:e]
                    data.append(ln)
                    j = e + 1
                    if ln.rstrip("\r") == "\\.":
                        break
                line += text.count("\n", i, min(j, n))
                units[-1] = (units[-1][0], units[-1][1] + "\n" + "\n".join(data))
                i = min(j, n)
                at_line_start = True
            continue
        if c == "\\" and "".join(buf).strip():
            # A meta-command ending a statement without ';' (\g, \gset, \gx, \crosstabview).
            k = text.find("\n", i)
            k = n if k < 0 else k
            buf.append(text[i:k])
            i = k
            flush()
            continue
        buf.append(c)
        i += 1
    flush()
    return units


# The meta-commands --safe keeps: output formats, variables, conditionals,
# describe commands, the extended protocol's.
SAFE_META = {"set", "unset", "pset", "a", "t", "x", "H", "C", "f", "T", "echo", "qecho", "warn", "if", "elif", "else",
             "endif", "gset", "gx", "g", "gdesc", "gexec", "crosstabview", "parse", "bind", "bind_named",
             "close_prepared", "sf", "sv", "z", "l", "encoding", "errverbose", "conninfo"}


def safe_unit(u):
    r"""The unit, or None when --safe drops it: a meta-command not in SAFE_META
    (\d... kept), \g or \gx with an argument (a file, |a program)."""
    def ok(cmd, arg):
        name = cmd.lstrip("\\")
        # A backquoted text in a meta-command's arguments is a shell command's output.
        if "`" in arg:
            return False
        if name in ("g", "gx") and arg.strip():
            return False
        return name in SAFE_META or (name.startswith("d") and name.rstrip("+S") != "") and name not in ("dp_file",)
    if u.startswith("\\"):
        m = re.match(r"\\(\S+)(.*)", u, re.S)
        return u if m and ok(m.group(1), m.group(2)) else None
    # A statement ended by a meta-command (\g, \gset, ...): the part after its last backslash at a line's end.
    m = re.search(r"\\(\w+)([^\\\n]*)$", u)
    if m and not ok(m.group(1), m.group(2)):
        return None
    return u


def marked(units, setup=""):
    out = [setup]
    for k, (_, u) in enumerate(units):
        out.append("\\echo %s %d\n" % (MARK, k))
        out.append(u + "\n")
    out.append("\\echo %s end\n" % MARK)
    return "".join(out)


def split_output(out):
    parts = {}
    cur = None
    for ln in out.splitlines(True):
        if ln.startswith(MARK + " "):
            w = ln[len(MARK) + 1:].strip()
            cur = None if w == "end" else int(w)
            if cur is not None:
                parts[cur] = []
            continue
        if cur is not None:
            parts[cur].append(ln)
    return {k: "".join(v) for k, v in parts.items()}


# ---- the servers


class Postgres:
    def __init__(self, pgbin, tmp, role="postgres"):
        self.pgbin = pgbin
        self.dir = os.path.join(tmp, "pg")
        self.sock = tmp
        # A Unix socket only; the port names it and keys the cluster's System V
        # memory: one per run, so that runs at once (ctest -j) do not wait on
        # each other's keys.
        self.port = str(50000 + os.getpid() % 10000)
        subprocess.run([os.path.join(pgbin, "initdb"), "-D", self.dir, "-U", "postgres", "-A", "trust", "--locale=C", "-E", "UTF8"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        opts = "-k %s -p %s -c listen_addresses='' -c TimeZone=UTC -c DateStyle=ISO,YMD -c IntervalStyle=postgres -c fsync=off" % (self.sock, self.port)
        subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", self.dir, "-l", os.path.join(tmp, "pg.log"), "-w", "-o", opts, "start"],
                       check=True, stdout=subprocess.DEVNULL)
        self.n = 0
        self.role = role
        if role != "postgres":
            # Not a superuser: a database's owner, what --safe's corpora get.
            subprocess.run([os.path.join(pgbin, "..", "bin", "psql"), "-X", "-q", "-h", self.sock, "-p", self.port, "-U", "postgres",
                            "-d", "postgres", "-c", "CREATE ROLE %s LOGIN NOSUPERUSER NOCREATEDB NOCREATEROLE" % role],
                           check=True, env=clean_env(), stdout=subprocess.DEVNULL)

    def fresh(self, psql, locale="C"):
        self.n += 1
        db = "t%d" % self.n
        # L1: a C.UTF-8 input's database the builtin provider's.
        lc = " TEMPLATE template0 LOCALE_PROVIDER builtin LOCALE 'C.UTF-8'" if locale == "C.UTF-8" else ""
        subprocess.run([psql, "-X", "-q", "-h", self.sock, "-p", self.port, "-U", "postgres", "-d", "postgres", "-c",
                        "CREATE DATABASE %s OWNER %s%s" % (db, self.role, lc)],
                       check=True, env=clean_env())
        return {"PGHOST": self.sock, "PGPORT": self.port, "PGUSER": self.role, "PGDATABASE": db}

    def stop(self):
        subprocess.run([os.path.join(self.pgbin, "pg_ctl"), "-D", self.dir, "-m", "immediate", "stop"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


class Msqld:
    def __init__(self, msqld, role="postgres", locale="C"):
        self.role = role
        self.p = subprocess.Popen([msqld, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--locale", locale], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = self.p.stdout.readline()
        self.port = line.split("127.0.0.1:")[1].split(",")[0]

    def env(self):
        return {"PGHOST": "127.0.0.1", "PGPORT": self.port, "PGUSER": self.role, "PGDATABASE": "memory"}

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        try:
            self.p.wait(timeout=30)
        except subprocess.TimeoutExpired:
            self.p.kill()


def input_locale(path):
    # L1: "-- pgdiff: locale C.UTF-8" among an input's first lines runs it in
    # C.UTF-8 databases on both sides; else C (initdb's --locale=C).
    with open(path, encoding="utf-8") as f:
        for _, line in zip(range(5), f):
            m = re.match(r"--\s*pgdiff:\s*locale\s+(\S+)", line)
            if m:
                return "C.UTF-8" if m.group(1).lower() in ("c.utf-8", "c.utf8") else "C"
    return "C"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    env.update({"PGSSLMODE": "disable", "PGCONNECT_TIMEOUT": "10", "PGTZ": "UTC", "LC_ALL": "C"})
    if extra:
        env.update(extra)
    return env


def run_psql(psql, env, script, cwd, timeout):
    try:
        # One stream: psql flushes its output before an error's message, so they
        # stay in order.
        r = subprocess.run([psql, "-X", "-f", "-"], input=script, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           env=clean_env(env), cwd=cwd, timeout=timeout)
        return r.stdout, None
    except subprocess.TimeoutExpired as e:
        out = (e.stdout or b"")
        return (out.decode() if isinstance(out, bytes) else out), "timeout"


# ---- comparing

FEATURE = re.compile(r"ERROR:  (syntax error|function .* does not exist|operator does not exist|type .* does not exist|"
                     r".*not supported|.*not implemented|unrecognized configuration parameter|relation \"(pg_|information_schema).*\" does not exist)")


SEPARATOR = re.compile(r"^-+(\+-+)*$")
FOOTER = re.compile(r"^\(\d+ rows?\)$")


def unordered(out):
    # A result's lines with its rows sorted: a query without ORDER BY gives
    # its rows in any order (PostgreSQL's in its plan's).
    lines = out.split("\n")
    for i, ln in enumerate(lines):
        if SEPARATOR.match(ln):
            for j in range(i + 1, len(lines)):
                if FOOTER.match(lines[j]):
                    return lines[:i + 1] + sorted(lines[i + 1:j]) + lines[j:]
            break
    return None


def classify(m, p, unit=""):
    if m == p:
        return "equal"
    if not re.search(r"(?i)\border\s+by\b", unit):
        um = unordered(m)
        if um is not None and um == unordered(p):
            return "equal"
    if "ERROR:" in m and "ERROR:" not in p and FEATURE.search(m):
        return "refused"
    return "different"


def normalize(s):
    # psql's location prefix carries the script's line: "psql:<stdin>:12: ".
    s = re.sub(r"^psql:<stdin>:\d+: ", "", s, flags=re.M)
    # A NOTIFY's sender: its process ID is the server's own.
    return re.sub(r"(received from server process with PID )\d+", r"\1N", s)


def read_expected(path):
    known = set()
    if os.path.exists(path):
        for ln in open(path):
            ln = ln.split("#", 1)[0].strip()
            if ln:
                known.add(int(ln))
    return known


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--msqld", default=os.path.join(ROOT, "build", "dev", "dsl-engine", "msqld"))
    ap.add_argument("--psql", default=shutil.which("psql"))
    ap.add_argument("--pgbin", default=None)
    ap.add_argument("--expect", default=None)
    ap.add_argument("--report", default=None)
    ap.add_argument("--show", type=int, default=0, help="print the first N differing units")
    ap.add_argument("--timeout", type=int, default=300)
    ap.add_argument("--setup", default=None)
    ap.add_argument("--safe", action="store_true")
    ap.add_argument("files", nargs="+")
    a = ap.parse_args()
    pgbin = a.pgbin or sorted([d for d in (os.path.join("/usr/lib/postgresql", v, "bin") for v in os.listdir("/usr/lib/postgresql"))
                               if os.path.exists(os.path.join(d, "initdb"))], key=lambda d: int(d.split("/")[-2]))[-1]

    tmp = tempfile.mkdtemp(prefix="pgd", dir=os.environ.get("PGDIFF_TMP", "/tmp"))
    role = "pgdiff" if a.safe else "postgres"
    setup = ""
    if a.setup:
        su = [u for _, u in split_units(open(a.setup, encoding="utf-8").read())]
        if a.safe:
            su = [u for u in su if safe_unit(u) is not None]
        setup = "\\set QUIET on\n" + "\n".join(su) + "\n\\set QUIET off\n"
    pg = Postgres(pgbin, tmp, role)
    failed = False
    rows = []
    details = []
    try:
        for f in a.files:
            units = split_units(open(f, encoding="utf-8").read())
            if a.safe:
                units = [(line, u) for line, u in units if safe_unit(u) is not None]
            script = marked(units, setup)
            # psql's working directory: an empty one of the run's per server, so
            # a script's files (\\copy, \\!) are its own, not the inputs'.
            mcwd, pcwd = tempfile.mkdtemp(dir=tmp), tempfile.mkdtemp(dir=tmp)
            locale = input_locale(f)
            ms = Msqld(a.msqld, role, locale)
            try:
                mout, mto = run_psql(a.psql, ms.env(), script, mcwd, a.timeout)
            finally:
                ms.stop()
            pout, pto = run_psql(a.psql, pg.fresh(a.psql, locale), script, pcwd, a.timeout)
            mparts, pparts = split_output(normalize(mout)), split_output(normalize(pout))
            counts = {"equal": 0, "refused": 0, "different": 0}
            diffs = []
            for k, (line, u) in enumerate(units):
                if k not in mparts and k not in pparts:
                    continue
                c = classify(mparts.get(k, "<not run>\n"), pparts.get(k, "<not run>\n"), u)
                counts[c] += 1
                if c != "equal":
                    diffs.append(k)
                    details.append((f, k, line, c, u, mparts.get(k, "<not run>\n"), pparts.get(k, "<not run>\n")))
            name = os.path.basename(f)
            note = (" (msqld %s)" % mto if mto else "") + (" (postgres %s)" % pto if pto else "")
            rows.append((name, len(units), counts, note))
            print("%-28s units %5d  equal %5d  refused %4d  different %4d%s" %
                  (name, len(units), counts["equal"], counts["refused"], counts["different"], note), flush=True)
            if a.expect:
                known = read_expected(os.path.join(a.expect, name + ".diffs"))
                new = [k for k in diffs if k not in known]
                gone = sorted(known - set(diffs))
                for k in new:
                    failed = True
                    _, _, line, c, u, m, p = next(d for d in details if d[0] == f and d[1] == k)
                    sys.stderr.write("NEW %s: unit %d (line %d) %s\n%s\n--- memoria\n%s--- postgresql\n%s\n" % (name, k, line, c, u, m, p))
                for k in gone:
                    failed = True
                    sys.stderr.write("FIXED %s: unit %d is equal now: remove it from %s.diffs\n" % (name, k, name))
        for (f, k, line, c, u, m, p) in details[:a.show]:
            print("\n=== %s unit %d (line %d): %s\n%s\n--- memoria\n%s--- postgresql\n%s" % (os.path.basename(f), k, line, c, u, m, p))
        if a.report:
            write_report(a.report, rows, details)
    finally:
        pg.stop()
        shutil.rmtree(tmp, ignore_errors=True)
    return 1 if failed else 0


def write_report(path, rows, details):
    tot = {"equal": 0, "refused": 0, "different": 0}
    for _, _, c, _ in rows:
        for k in tot:
            tot[k] += c[k]
    with open(path, "w") as o:
        o.write("# pgdiff report\n\n| file | units | equal | refused | different |\n|---|---|---|---|---|\n")
        for name, n, c, note in rows:
            o.write("| %s%s | %d | %d | %d | %d |\n" % (name, note, n, c["equal"], c["refused"], c["different"]))
        o.write("| **total** | | %d | %d | %d |\n\n" % (tot["equal"], tot["refused"], tot["different"]))
        for (f, k, line, c, u, m, p) in details:
            o.write("## %s unit %d (line %d): %s\n\n```sql\n%s\n```\n\nmemoria:\n```\n%s```\npostgresql:\n```\n%s```\n\n"
                    % (os.path.basename(f), k, line, c, u, m, p))


if __name__ == "__main__":
    sys.exit(main())
