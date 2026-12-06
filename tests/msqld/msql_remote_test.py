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
import signal
import subprocess
import sys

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


class Msqld:
    def __init__(self, *args):
        self.p = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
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
    finally:
        subprocess.run([os.path.join(pgbin, "pg_ctl"), "-D", data, "-m", "immediate", "stop"], capture_output=True)
        subprocess.run(["rm", "-rf", data])


against_msqld()
against_postgresql()
if failures:
    sys.stderr.write("%d failed\n" % len(failures))
    sys.exit(1)
print("ok")
