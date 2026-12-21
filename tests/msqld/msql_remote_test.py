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

# msql's remote connections (docs/msql-design.md, M-d):
#  - against msqld: tests/msql/formats.sql prints PostgreSQL's output
#    (formats.expected); SCRAM with PGPASSWORD and ~/.pgpass, a wrong password,
#    TLS with sslmode=require and verify-full, \conninfo, a URI target;
#  - against PostgreSQL (a temporary cluster, when initdb is found): the same
#    output, and errors with LINE and the caret as psql prints them.
#
#   msql_remote_test.py MSQLD MSQL PSQL WORKDIR

import glob
import os
import pty
import select
import signal
import subprocess
import sys
import time

MSQLD, MSQL, PSQL, WORK = sys.argv[1:5]
HERE = os.path.dirname(os.path.abspath(__file__))
FORMATS = os.path.join(HERE, "..", "msql", "formats.sql")
EXPECTED = open(os.path.join(HERE, "..", "msql", "formats.expected")).read()
os.makedirs(WORK, exist_ok=True)
failures = []
ENV = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
ENV["HOME"] = WORK   # no ~/.pgpass of the user's


def check(cond, what):
    if not cond:
        failures.append(what)
        sys.stderr.write("FAILED: %s\n" % what)


def msql(*args, env=None, stdin=None):
    return subprocess.run([MSQL, "-X", *args], capture_output=True, text=True, env=dict(ENV, **(env or {})), input=stdin, timeout=120)


def on_terminal(args, answer, env=None):
    """msql on a pseudo-terminal (its /dev/tty): `answer` typed after the
    password prompt; the whole output and the exit code."""
    pid, fd = pty.fork()
    if pid == 0:
        os.execve(MSQL, [MSQL, "-X", *args], dict(ENV, **(env or {})))
    out, sent = b"", False
    while True:
        r, _, _ = select.select([fd], [], [], 30)
        if not r:
            os.kill(pid, signal.SIGKILL)   # no prompt: the test fails, not hangs
            break
        try:
            b = os.read(fd, 4096)
        except OSError:
            break
        if not b:
            break
        out += b
        if not sent and b"Password for user" in out:
            os.write(fd, answer.encode() + b"\n")
            sent = True
    _, status = os.waitpid(pid, 0)
    return out.decode(errors="replace"), os.waitstatus_to_exitcode(status)


class Msqld:
    def __init__(self, *args):
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        self.port = self.p.stdout.readline().split("127.0.0.1:")[1].split(",")[0]

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        self.p.wait(timeout=30)


ERRORS = ("SELECT x FROM nope;\nSELECT 1 +\n 'a'::int;\n"
          "SELECT 'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa' || nosuchcolumn || "
          "'bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb';\n"
          "SELECT 'Ünïcödé 日本語' || nosuch;\n")


def against_msqld():
    s = Msqld()
    try:
        r = msql("-h", "127.0.0.1", "-p", s.port, "-U", "tester", "-d", "app", "-f", FORMATS)
        check(r.stdout == EXPECTED, "msql -> msqld: formats.sql prints PostgreSQL's output\n" + r.stderr)
        r = msql("postgresql://tester@127.0.0.1:%s/app?sslmode=disable&application_name=t1" % s.port, "-c", "SHOW application_name", "-A", "-t")
        check(r.stdout == "t1\n", "a URI target and its parameters: %r %r" % (r.stdout, r.stderr))
        r = msql("-h", "127.0.0.1", "-p", s.port, "-c", "\\conninfo")
        check("Server: 17.0 (Memoria SQL)" in r.stdout and 'on host "127.0.0.1"' in r.stdout, "\\conninfo: %r" % r.stdout)
        # The environment's PGAPPNAME and PGOPTIONS (its -c pairs).
        tcp = "host=127.0.0.1 port=%s sslmode=disable" % s.port
        r = msql(tcp, "-A", "-t", "-c", "SHOW application_name", env={"PGAPPNAME": "envapp"})
        check(r.stdout == "envapp\n", "PGAPPNAME: %r %r" % (r.stdout, r.stderr))
        r = msql(tcp, "-A", "-t", "-c", "SHOW search_path", env={"PGOPTIONS": "-c search_path=foo,public"})
        check(r.stdout == "foo, public\n", "PGOPTIONS: %r %r" % (r.stdout, r.stderr))
        # conninfo: quoted values, a URI's percent-decoding, a string in dbname, a [v6] host.
        r = msql("host='127.0.0.1' port=%s sslmode=disable application_name='a b'" % s.port, "-A", "-t", "-c", "SHOW application_name")
        check(r.stdout == "a b\n", "a quoted key=value: %r %r" % (r.stdout, r.stderr))
        r = msql("postgresql://us%%40er@127.0.0.1:%s/db?application_name=x%%20y&sslmode=disable" % s.port, "-A", "-t",
                 "-c", "SELECT current_user, current_setting('application_name')")
        check(r.stdout == "us@er|x y\n", "a URI's percent-decoding: %r %r" % (r.stdout, r.stderr))
        r = msql("dbname='host=127.0.0.1 port=%s sslmode=disable application_name=indb'" % s.port, "-A", "-t", "-c", "SHOW application_name")
        check(r.stdout == "indb\n", "a connection string in dbname: %r %r" % (r.stdout, r.stderr))
        r = msql("postgresql://[::1]:%s/db" % s.port, "-c", "SELECT 1")
        check(r.returncode == 2 and 'connection to server at "::1", port %s failed' % s.port in r.stderr, "a [v6] host: %r" % r.stderr)
        # sslmode prefer and allow on a server without TLS: plain.
        for mode in ("prefer", "allow"):
            r = msql("host=127.0.0.1 port=%s sslmode=%s" % (s.port, mode), "-c", "\\conninfo")
            check(r.returncode == 0 and "SSL connection" not in r.stdout, "sslmode=%s without TLS: %r %r" % (mode, r.stdout, r.stderr))
        # COPY FROM STDIN's data from the script; COPY TO STDOUT's to the output.
        script = os.path.join(WORK, "copy.sql")
        with open(script, "w") as f:
            f.write("CREATE TABLE cp(a int, b text);\nCOPY cp FROM stdin;\n1\tone\n2\ttwo\n\\.\nCOPY cp TO STDOUT (FORMAT csv);\n")
        r = msql(tcp, "-f", script)
        check(r.stdout == "CREATE TABLE\nCOPY 2\n1,one\n2,two\n", "COPY through msql: %r %r" % (r.stdout, r.stderr))
    finally:
        s.stop()

    # A server of many databases (docs/msqld-databases-design.md, DB5):
    # \l lists them, \c DBNAME [USER [HOST [PORT]]] goes to another of the
    # server's ('-': the current one's); a database not there keeps the old.
    data = os.path.join(WORK, "data")
    subprocess.run(["rm", "-rf", data])
    s = Msqld("--data", data)
    try:
        script = os.path.join(WORK, "dbs.sql")
        with open(script, "w") as f:
            f.write("CREATE DATABASE app;\n\\l\n\\c app\nSELECT current_database();\n\\c - - 127.0.0.1 -\nSELECT current_database();\n"
                    "\\c nope\nSELECT current_database();\n\\c postgres tester\nSELECT current_database(), current_user;\n")
        r = msql("-h", "127.0.0.1", "-p", s.port, "-U", "tester", "-d", "postgres", "-A", "-t", "-q", "-f", script)
        # The databases' owner: the cluster's bootstrap superuser (CL4).
        check(r.stdout == "app|postgres|UTF8|C.UTF-8|C.UTF-8\npostgres|postgres|UTF8|C.UTF-8|C.UTF-8\napp\napp\napp\npostgres|tester\n"
              and 'database "nope" does not exist' in r.stderr and "Previous connection kept" in r.stdout + r.stderr,
              "\\l and \\c DBNAME: %r %r" % (r.stdout, r.stderr))
        # A-R6: names with a '.', a space, quotes, as psql's \c reads them
        # (were: a name with a '.' opened a file of that name in the working
        # directory; double quotes were kept and a space split the name);
        # short options together ("-Atq").
        names = ["a.b", "My DB", "it's", 'q"x']
        with open(script, "w") as f:
            for n in names:
                f.write('CREATE DATABASE "%s";\n' % n.replace('"', '""'))
            f.write('\\c a.b\nSELECT current_database();\n\\c "My DB"\nSELECT current_database();\n'
                    "\\c 'My DB'\nSELECT current_database();\n\\c \"it's\"\nSELECT current_database();\n"
                    '\\c "q""x"\nSELECT current_database();\n\\c -\nSELECT current_database();\n'
                    '\\c\nSELECT current_database();\n')
        cwd = os.path.join(WORK, "cwd")
        os.makedirs(cwd, exist_ok=True)
        r = subprocess.run([MSQL, "-h", "127.0.0.1", "-p", s.port, "-U", "tester", "-d", "postgres", "-Atq", "-f", script],
                           capture_output=True, text=True, cwd=cwd)
        check(r.stdout == "a.b\nMy DB\nMy DB\nit's\nq\"x\nq\"x\nq\"x\n" and r.stderr == "" and os.listdir(cwd) == [],
              "\\c NAME as psql reads it: %r %r %r" % (r.stdout, r.stderr, os.listdir(cwd)))
        # A-R9: psql's \l+ and \db (pg_database_size, pg_tablespace,
        # pg_has_role, pg_tablespace_location) against a server's databases.
        if PSQL:
            r = subprocess.run([PSQL, "-X", "-h", "127.0.0.1", "-p", s.port, "-U", "tester", "-d", "postgres", "-A", "-t",
                                "-c", "\\l+", "-c", "\\db", "-c", "SELECT pg_database_size('a.b') > 0, pg_database_size(1) IS NULL"],
                               capture_output=True, text=True, env=ENV)
            lines = r.stdout.splitlines()
            check(r.returncode == 0 and r.stderr == "" and any(l.startswith("a.b|") and "|pg_default|" in l and " kB|" in l for l in lines)
                  and "pg_default|postgres|" in lines and "pg_global|postgres|" in lines and lines[-1] == "t|t",
                  "psql's \\l+ and \\db: %r %r" % (r.stdout, r.stderr))
    finally:
        s.stop()

    verifier = subprocess.run([MSQLD, "--make-verifier"], input="pencil\n", capture_output=True, text=True).stdout.strip()
    passwords = os.path.join(WORK, "passwords")
    with open(passwords, "w") as f:
        f.write("alice:%s\n" % verifier)
    cert, key = os.path.join(WORK, "cert.pem"), os.path.join(WORK, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-subj", "/CN=localhost",
                    "-addext", "subjectAltName=DNS:localhost,IP:127.0.0.1", "-days", "2", "-keyout", key, "-out", cert],
                   check=True, capture_output=True)
    s = Msqld("--passwords", passwords, "--tls-cert", cert, "--tls-key", key)
    try:
        base = "host=127.0.0.1 port=%s user=alice dbname=app" % s.port
        r = msql(base + " sslmode=disable", "-c", "SELECT 'scram' AS x", "-A", "-t", env={"PGPASSWORD": "pencil"})
        check(r.stdout == "scram\n", "SCRAM with PGPASSWORD: %r %r" % (r.stdout, r.stderr))
        r = msql(base + " sslmode=disable", "-c", "SELECT 1", env={"PGPASSWORD": "wrong"})
        check(r.returncode == 2 and 'FATAL:  password authentication failed for user "alice"' in r.stderr, "a wrong password: %r" % r.stderr)
        with open(os.path.join(WORK, ".pgpass"), "w") as f:
            f.write("127.0.0.1:%s:*:alice:pencil\n" % s.port)
        os.chmod(os.path.join(WORK, ".pgpass"), 0o600)
        r = msql(base + " sslmode=require", "-c", "\\conninfo")
        check("SSL connection (protocol: TLSv1.3" in r.stdout and "ALPN: postgresql" in r.stdout, "TLS and ~/.pgpass: %r %r" % (r.stdout, r.stderr))
        r = msql(base + " sslmode=verify-full sslrootcert=" + cert, "-c", "SELECT 'verified' AS x", "-A", "-t")
        check(r.stdout == "verified\n", "verify-full against the certificate: %r %r" % (r.stdout, r.stderr))
        r = msql(base.replace("127.0.0.1", "localhost") + " sslmode=verify-full sslrootcert=" + os.path.join(WORK, "passwords"), "-c", "SELECT 1")
        check(r.returncode == 2, "verify-full with a root file that is not a certificate fails")
        os.remove(os.path.join(WORK, ".pgpass"))
        # PGPASSFILE: a password file elsewhere.
        other = os.path.join(WORK, "other.pgpass")
        with open(other, "w") as f:
            f.write("*:*:*:alice:pencil\n")
        os.chmod(other, 0o600)
        r = msql(base + " sslmode=disable", "-A", "-t", "-c", "SELECT 'passfile'", env={"PGPASSFILE": other})
        check(r.stdout == "passfile\n", "PGPASSFILE: %r %r" % (r.stdout, r.stderr))
        # sslmode prefer takes TLS when the server has it; allow tries plain first.
        r = msql(base + " sslmode=prefer", "-c", "\\conninfo", env={"PGPASSWORD": "pencil"})
        check("SSL connection (protocol: TLSv1.3" in r.stdout, "sslmode=prefer with TLS: %r %r" % (r.stdout, r.stderr))
        r = msql(base + " sslmode=allow", "-c", "\\conninfo", env={"PGPASSWORD": "pencil"})
        check(r.returncode == 0 and "SSL connection" not in r.stdout, "sslmode=allow: plain first: %r %r" % (r.stdout, r.stderr))
        # -W: the password asked on the terminal, not echoed.
        out, rc = on_terminal(["-h", "127.0.0.1", "-p", s.port, "-U", "alice", "-d", "app", "-W", "-A", "-t", "-c", "SELECT 'asked'"],
                              "pencil")
        check(rc == 0 and "Password for user alice: " in out and "asked" in out and "pencil" not in out,
              "-W's prompt: %r %d" % (out, rc))
    finally:
        s.stop()


def against_postgresql():
    bins = sorted(glob.glob("/usr/lib/postgresql/*/bin"))
    if not bins or not os.path.exists(os.path.join(bins[-1], "initdb")) or not os.path.exists(PSQL):
        print("no PostgreSQL server here: msql against it skipped")
        return
    pgbin = bins[-1]
    data, sock = os.path.join(WORK, "pgdata"), os.path.join(WORK, "pgsock")
    os.makedirs(sock, exist_ok=True)
    subprocess.run(["rm", "-rf", data])
    subprocess.run([os.path.join(pgbin, "initdb"), "-D", data, "-U", "postgres", "-A", "trust", "--locale=C", "-E", "UTF8"], check=True, capture_output=True)
    port = "54341"
    subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", data, "-l", os.path.join(WORK, "pg.log"), "-w", "-o",
                    "-k %s -p %s -c listen_addresses='' -c TimeZone=UTC -c DateStyle=ISO,MDY" % (sock, port), "start"], check=True, capture_output=True)
    try:
        r = msql("-h", sock, "-p", port, "-U", "postgres", "-d", "postgres", "-f", FORMATS)
        check(r.stdout == EXPECTED, "msql -> PostgreSQL: formats.sql prints psql's output\n" + r.stderr)
        script = os.path.join(WORK, "errors.sql")
        with open(script, "w") as f:
            f.write(ERRORS)
        r = msql("-h", sock, "-p", port, "-U", "postgres", "-d", "postgres", "-f", script)
        p = subprocess.run([PSQL, "-X", "-h", sock, "-p", port, "-U", "postgres", "-d", "postgres", "-f", script], capture_output=True, text=True, env=ENV)
        check(r.stderr == p.stderr.replace("psql:", "msql:"), "errors as psql prints them:\n%s\n---\n%s" % (p.stderr, r.stderr))
        options_as_psql(sock, port)
        copy_binary_as_postgresql(sock, port)
        copy_files_as_postgresql(sock, port)
        copy_review_as_postgresql(sock, port)
        auth_md5_cleartext(pgbin, data, sock, port)
        cancel(sock, port)
    finally:
        subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", data, "-m", "immediate", "stop"], capture_output=True)
        subprocess.run(["rm", "-rf", data])


OPTIONS_SCRIPT = ("SELECT 1 AS a, NULL AS b, 'x,y' AS c;\nCREATE TABLE o1(a int);\nINSERT INTO o1 VALUES (1);\n"
                  "SELECT nope;\nSELECT 2 AS z;\n")


def options_as_psql(sock, port):
    """msql's command-line options print what psql's do (stdout, stderr, the
    exit code), the same script against the same server."""
    script = os.path.join(WORK, "options.sql")
    with open(script, "w") as f:
        f.write(OPTIONS_SCRIPT)
    conn = ["-h", sock, "-p", port, "-U", "postgres", "-d", "postgres"]
    for opts in (["-v", "ON_ERROR_STOP=1"], ["-1"], ["-q"], ["-x"], ["-t"], ["-A", "-F", ";"], ["--csv"],
                 ["-P", "null=NIL"], ["-q", "-x", "-P", "null=NIL"], ["-A", "-t", "-P", "fieldsep=#"]):
        outs = []
        for prog in (PSQL, MSQL):
            subprocess.run([PSQL, "-X", *conn, "-q", "-c", "DROP TABLE IF EXISTS o1"], capture_output=True, env=ENV)
            p = subprocess.run([prog, "-X", *conn, *opts, "-f", script], capture_output=True, text=True, env=ENV)
            outs.append((p.stdout, p.stderr.replace("psql:", "msql:"), p.returncode))
        check(outs[0] == outs[1], "msql %s as psql:\n%r\n---\n%r" % (" ".join(opts), outs[0], outs[1]))
    # -o: the results to a file.
    for prog, name in ((PSQL, "o-psql.txt"), (MSQL, "o-msql.txt")):
        subprocess.run([prog, "-X", *conn, "-o", os.path.join(WORK, name), "-c", "SELECT 5 AS a"], capture_output=True, env=ENV)
    check(open(os.path.join(WORK, "o-psql.txt")).read() == open(os.path.join(WORK, "o-msql.txt")).read(), "-o's file as psql's")


BINARY_QUERY = ("SELECT 1::int2 AS a, -2::int4 AS b, 3000000000::int8 AS c, 1.5::float4 AS d, -2.25::float8 AS e, "
                "true AS f, 'tëxt'::text AS g, 'ab'::varchar(3) AS h, 'x '::char(2) AS i, '\\x00ff'::bytea AS j, "
                "date '2026-12-11' AS k, time '10:11:12.5' AS l, timestamp '2026-12-11 10:11:12' AS m, "
                "timestamptz '2026-12-11 10:11:12+00' AS n, interval '1 year 2 days 3 hours' AS o, "
                "123.4500::numeric AS p, -0.001::numeric AS q, 'NaN'::numeric AS r, '{\"k\": [1, 2]}'::jsonb AS s, "
                "'[1, 2]'::json AS t, ARRAY[1, NULL, 3] AS u, ARRAY['a', 'b c'] AS v, NULL::int AS w, 7::oid AS x "
                "UNION ALL SELECT 0::int2, 0, 0, 0, 0, false, '', '', '', '', date '1999-01-01', time '00:00', "
                "timestamp '1999-01-01', timestamptz '1999-01-01 00:00+00', interval '0', 0, 0, 0, '[]', '{}', "
                "ARRAY[]::int[], ARRAY[]::text[], 1, 0")
BINARY_TABLE = ("CREATE TABLE cb(a int2, b int4, c int8, d float4, e float8, f bool, g text, h varchar(3), i char(2), j bytea, "
                "k date, l time, m timestamp, n timestamptz, o interval, p numeric, q numeric, r numeric, s jsonb, t json, "
                "u int[], v text[], w int, x oid)")


def copy_binary_as_postgresql(sock, port):
    """COPY's FORMAT binary (docs/sql-copy-design.md, C3): msqld's bytes are
    PostgreSQL's, and a file PostgreSQL wrote loads into msqld."""
    pg = ["-h", sock, "-p", port, "-U", "postgres", "-d", "postgres"]
    pg_file, ms_file = os.path.join(WORK, "pg.bin"), os.path.join(WORK, "ms.bin")
    p = subprocess.run([PSQL, "-X", *pg, "-c", "SET TimeZone = 'UTC'", "-c", "\\copy (%s) to '%s' (format binary)" % (BINARY_QUERY, pg_file)],
                       capture_output=True, text=True, env=ENV)
    check(p.returncode == 0, "psql's binary COPY: %s" % p.stderr)
    s = Msqld()
    try:
        tcp = ["host=127.0.0.1 port=%s sslmode=disable" % s.port]
        r = msql(*tcp, "-c", "SET TimeZone = 'UTC'", "-c", "\\copy (%s) to '%s' (format binary)" % (BINARY_QUERY, ms_file))
        check(r.returncode == 0, "msql's binary COPY: %s" % r.stderr)
        a, b = open(pg_file, "rb").read(), open(ms_file, "rb").read()
        check(a == b, "COPY BINARY's bytes as PostgreSQL's (%d and %d bytes; first difference at %s)"
              % (len(a), len(b), next((i for i in range(min(len(a), len(b))) if a[i] != b[i]), min(len(a), len(b)))))
        # PostgreSQL's file into msqld: the rows as PostgreSQL reads them.
        script = os.path.join(WORK, "load.sql")
        with open(script, "w") as f:
            f.write("SET TimeZone = 'UTC';\n%s;\n\\copy cb from '%s' (format binary)\nSELECT * FROM cb ORDER BY a;\n" % (BINARY_TABLE, pg_file))
        r = msql(*tcp, "-f", script)
        q = subprocess.run([PSQL, "-X", *pg, "-f", script], capture_output=True, text=True, env=ENV)
        check(r.stdout == q.stdout and r.stderr == "" and "COPY 2" in r.stdout, "PostgreSQL's binary file loaded:\n%s\n---\n%s%s" % (q.stdout, r.stdout, r.stderr))
        subprocess.run([PSQL, "-X", *pg, "-q", "-c", "DROP TABLE cb"], capture_output=True, env=ENV)
    finally:
        s.stop()


def copy_files_as_postgresql(sock, port):
    """COPY to and from the server's files (C4): the embedded msql (its
    process is the user) prints what psql against PostgreSQL's superuser does."""
    d = os.path.join(WORK, "files")
    os.makedirs(d, exist_ok=True)
    script = os.path.join(WORK, "files.sql")
    with open(script, "w") as f:
        f.write("""CREATE TABLE cf(a int, b text);
INSERT INTO cf VALUES (1, 'x'), (2, NULL), (3, 'tab\tnl\n');
COPY cf TO '{d}/cf.txt';
COPY cf TO '{d}/cf.csv' (FORMAT csv, HEADER);
COPY (SELECT a, b FROM cf WHERE a > 1) TO '{d}/cf.bin' (FORMAT binary);
CREATE TABLE cg(a int, b text);
COPY cg FROM '{d}/cf.txt';
COPY cg FROM '{d}/cf.csv' (FORMAT csv, HEADER MATCH);
COPY cg FROM '{d}/cf.bin' (FORMAT binary);
SELECT a, b FROM cg ORDER BY a, b;
COPY cg TO 'relative.txt';
COPY cg FROM '{d}/missing.txt';
COPY cg FROM '{d}';
COPY cg TO '{d}';
COPY cg TO '{d}/no/such/dir.txt';
COPY cg FROM '{d}/cf.csv' (FORMAT csv);
DROP TABLE cf, cg;
""".format(d=d))
    p = subprocess.run([PSQL, "-X", "-h", sock, "-p", port, "-U", "postgres", "-d", "postgres", "-f", script], capture_output=True, text=True, env=ENV)
    pg_files = {n: open(os.path.join(d, n), "rb").read() for n in ("cf.txt", "cf.csv", "cf.bin")}
    r = msql("-f", script)
    ms_files = {n: open(os.path.join(d, n), "rb").read() for n in ("cf.txt", "cf.csv", "cf.bin")}
    check((r.stdout, r.stderr) == (p.stdout, p.stderr.replace("psql:", "msql:")),
          "COPY's files as PostgreSQL's:\n%s%s\n---\n%s%s" % (p.stdout, p.stderr, r.stdout, r.stderr))
    check(pg_files == ms_files, "COPY's files' bytes as PostgreSQL's: %r\n%r" % (pg_files, ms_files))


def copy_review_as_postgresql(sock, port):
    """Q-R21 (docs/sql-ctr-review.md): COPY's cases the review found, the
    embedded msql against psql and PostgreSQL: binary values checked as the
    types' recv functions check them, a failed COPY's data skipped, its
    messages at the data's end, \\copy's client errors, quoted option values,
    COPY FROM's WHERE, parameters, ON_ERROR set_null's notices, an end marker
    without its newline."""
    import struct
    d = os.path.join(WORK, "q21")
    os.makedirs(d, exist_ok=True)
    hdr = b"PGCOPY\n\xff\r\n\0" + b"\0" * 8

    def tup(*fields):
        b = struct.pack(">h", len(fields))
        for f in fields:
            b += struct.pack(">i", len(f)) + f
        return b

    def arr(elem_oid, elems, flags=0, lower=1):
        b = struct.pack(">iiI", 1, flags, elem_oid) + struct.pack(">ii", len(elems), lower)
        for e in elems:
            b += struct.pack(">i", len(e)) + e
        return b

    files = {
        "text_ff": tup(b"a\xff"),
        "text_nul": tup(b"a\x00b"),
        "json_ff": tup(b'"\xff"'),
        "textarr_ff": tup(arr(25, [b"\xff"])),
        "name_long": tup(b"x" * 70),
        "time_over": tup(struct.pack(">q", 86400000001)),
        "time_neg": tup(struct.pack(">q", -1)),
        "intarr_text": tup(arr(25, [b"7"])),
        "intarr_int8": tup(arr(20, [struct.pack(">q", 7)])),
        "intarr_flags": tup(arr(23, [struct.pack(">i", 7)], flags=3)),
        "intarr_short": tup(arr(23, [b"\0\7"])),
        "intarr_long": tup(arr(23, [b"\0\0\0\0\7"])),
        "int_long": tup(b"\0\0\0\0\7"),
        "num_digit": tup(struct.pack(">hhhhh", 1, 0, 0, 0, 10000)),
        "num_sign": tup(struct.pack(">hhhhh", 1, 0, 0x1234, 0, 1)),
        "num_scale": tup(struct.pack(">hhhhh", 1, 0, 0, -1, 1)),
        "jsonb_v2": tup(b"\x02{}"),
    }
    for n, body in files.items():
        with open(os.path.join(d, n + ".bin"), "wb") as f:
            f.write(hdr + body + b"\xff\xff")
    with open(os.path.join(d, "eof_mark.txt"), "wb") as f:
        f.write(b"1\tx\n\\.")
    with open(os.path.join(d, "bad_utf8_eol.txt"), "wb") as f:
        f.write(b"1\tx\xe2\x82\n")
    script = os.path.join(WORK, "q21.sql")
    loads = "".join("COPY {t} FROM '{d}/{n}.bin' (FORMAT binary);\n".format(t=t, d=d, n=n) for n, t in (
        ("text_ff", "bt"), ("text_nul", "bt"), ("json_ff", "bj"), ("textarr_ff", "bta"), ("name_long", "bn"),
        ("time_over", "btm"), ("time_neg", "btm"), ("intarr_text", "bia"), ("intarr_int8", "bia"), ("intarr_flags", "bia"),
        ("intarr_short", "bia"), ("intarr_long", "bia"), ("int_long", "bi"), ("num_digit", "bnum"), ("num_sign", "bnum"),
        ("num_scale", "bnum"), ("jsonb_v2", "bjb")))
    with open(script, "w") as f:
        f.write("""CREATE TABLE bt(a text); CREATE TABLE bj(a json); CREATE TABLE bta(a text[]); CREATE TABLE bn(a name);
CREATE TABLE btm(a time); CREATE TABLE bia(a int4[]); CREATE TABLE bi(a int4); CREATE TABLE bnum(a numeric); CREATE TABLE bjb(a jsonb);
""" + loads + """SELECT (SELECT count(*) FROM bt) + (SELECT count(*) FROM bj) + (SELECT count(*) FROM bta) + (SELECT count(*) FROM bn)
     + (SELECT count(*) FROM btm) + (SELECT count(*) FROM bia) + (SELECT count(*) FROM bi) + (SELECT count(*) FROM bnum) AS loaded;
CREATE TABLE t(a int, b text);
COPY t FROM '{d}/eof_mark.txt';
COPY t FROM '{d}/bad_utf8_eol.txt';
COPY nosuch FROM stdin;
2	x
\\.
SELECT 5 AS after_failed_copy;
BEGIN;
COPY t (a, a) FROM stdin;
3	y
\\.
ROLLBACK;
COPY (SELECT 1 WHERE false) TO stdout;
\\copy t from '{d}'
\\copy t from '{d}/missing.txt'
CREATE TABLE sn(a int, b int, c int);
COPY sn FROM stdin (ON_ERROR set_null, LOG_VERBOSITY verbose);
x	y	1
1	z	2
3	4	5
\\.
SELECT * FROM sn ORDER BY c;
CREATE TABLE "Q"("A" int, b text);
INSERT INTO "Q" VALUES (1, 'x');
COPY "Q" TO stdout (FORMAT csv, FORCE_QUOTE ("A"));
COPY "Q" ("A") TO stdout (FORMAT csv, FORCE_QUOTE ("A", "A"));
COPY "Q" TO stdout (FORMAT "csv", HEADER "true");
COPY "Q" FROM stdin (FORMAT csv, FORCE_NULL ("b"));
2,""
\\.
SELECT * FROM "Q" ORDER BY 1;
COPY t FROM stdin WHERE (SELECT true);
1	x
\\.
COPY t FROM stdin WHERE EXISTS (SELECT 1);
1	x
\\.
COPY t FROM stdin WHERE count(*) > 0;
1	x
\\.
COPY t FROM stdin WHERE row_number() OVER () > 0;
1	x
\\.
COPY t FROM stdin WHERE generate_series(1, 2) > 0;
1	x
\\.
COPY (SELECT $1) TO stdout;
COPY (SELECT 1 WHERE 2 = $2) TO stdout;
SELECT count(*) FROM t;
""".format(d=d))
    p = subprocess.run([PSQL, "-X", "-h", sock, "-p", port, "-U", "postgres", "-d", "postgres", "-f", script], capture_output=True, text=True, env=ENV)
    r = msql("-f", script)
    subprocess.run([PSQL, "-X", "-q", "-h", sock, "-p", port, "-U", "postgres", "-d", "postgres", "-c",
                    'DROP TABLE bt, bj, bta, bn, btm, bia, bi, bnum, bjb, t, sn, "Q"'], capture_output=True, env=ENV)
    check((r.stdout, r.stderr) == (p.stdout, p.stderr.replace("psql:", "msql:")),
          "Q-R21's COPY cases as PostgreSQL's:\n%s%s\n---\n%s%s" % (p.stdout, p.stderr, r.stdout, r.stderr))


def auth_md5_cleartext(pgbin, data, sock, port):
    """md5 and cleartext passwords (pg_hba's md5 and password methods)."""
    conn = ["-h", sock, "-p", port, "-d", "postgres"]
    subprocess.run([PSQL, "-X", *conn, "-U", "postgres", "-q", "-c",
                    "SET password_encryption = 'md5'; CREATE ROLE md5u LOGIN PASSWORD 'md5pw'; "
                    "SET password_encryption = 'scram-sha-256'; CREATE ROLE clearu LOGIN PASSWORD 'clearpw'"],
                   check=True, capture_output=True, env=ENV)
    hba = os.path.join(data, "pg_hba.conf")
    old = open(hba).read()
    with open(hba, "w") as f:
        f.write("local all md5u md5\nlocal all clearu password\n" + old)
    subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", data, "reload"], check=True, capture_output=True)
    time.sleep(0.5)
    for user, pw in (("md5u", "md5pw"), ("clearu", "clearpw")):
        r = msql(*conn, "-U", user, "-A", "-t", "-c", "SELECT current_user", env={"PGPASSWORD": pw})
        check(r.stdout == user + "\n", "%s's password: %r %r" % (user, r.stdout, r.stderr))
        r = msql(*conn, "-U", user, "-c", "SELECT 1", env={"PGPASSWORD": "wrong"})
        check(r.returncode == 2 and 'password authentication failed for user "%s"' % user in r.stderr, "%s, a wrong password: %r" % (user, r.stderr))


def cancel(sock, port):
    """Ctrl-C while a query runs: msql's CancelRequest ends it."""
    p = subprocess.Popen([MSQL, "-X", "-h", sock, "-p", port, "-U", "postgres", "-d", "postgres", "-c", "SELECT pg_sleep(60)"],
                         stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, env=ENV)
    time.sleep(1.5)
    t0 = time.time()
    p.send_signal(signal.SIGINT)
    out, err = p.communicate(timeout=30)
    check(time.time() - t0 < 10 and "canceling statement due to user request" in err, "Ctrl-C's CancelRequest: %r" % err)


against_msqld()
against_postgresql()
if failures:
    sys.stderr.write("%d failed\n" % len(failures))
    sys.exit(1)
print("ok")
