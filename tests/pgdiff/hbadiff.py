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

# Series 13 H-R14 (docs/pg-gaps-cluster-review.md): pg_hba.conf's reading
# (CL6) against PostgreSQL 19's. Each hostile file is written as PostgreSQL's
# pg_hba.conf (a cluster of this test's own; its logins keep the rules loaded
# at its start, as a file is read again only at a reload) and as msqld's
# DIR/pg_hba.conf (msqld started without one: its logins are trusted), and
# pg_hba_file_rules of both are compared: every line's fields, or its error.
# The files are handwritten attacks (quoting, continuations, includes and
# their loops, regexes, addresses, masks, options) and random lines made of
# the tokens of the format.
#
#   hbadiff.py MSQLD PSQL [PGBIN] WORKDIR   (ctest: hbadiff)

import os
import random
import shutil
import signal
import subprocess
import sys
import time

MSQLD, PSQL = sys.argv[1], sys.argv[2]
if len(sys.argv) > 4:
    PGBIN, WORK = sys.argv[3], sys.argv[4]
else:
    WORK = sys.argv[3]
    PGBIN = sorted([d for d in (os.path.join("/usr/lib/postgresql", v, "bin") for v in os.listdir("/usr/lib/postgresql"))
                    if os.path.exists(os.path.join(d, "initdb"))], key=lambda d: int(d.split("/")[-2]))[-1]

COLUMNS = "line_number, type, database, user_name, address, netmask, auth_method, options, error"
failures = []


def env():
    e = {k: v for k, v in os.environ.items() if not k.startswith("PG")}
    e["PGCONNECT_TIMEOUT"] = "10"
    return e


def psql(args, sql):
    p = subprocess.run([PSQL, "-X", "-A", "-t", "-F", "|", *args, "-c", sql], capture_output=True, text=True, env=env(), timeout=60)
    return (p.stdout + p.stderr).strip()


def make_cert():
    cert, key = os.path.join(WORK, "cert.pem"), os.path.join(WORK, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes",
                    "-subj", "/CN=localhost", "-days", "2", "-keyout", key, "-out", cert],
                   check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    os.chmod(key, 0o600)
    return cert, key


class Pg:
    def __init__(self, cert, key):
        self.dir = os.path.join(WORK, "pg")
        self.sock = WORK
        self.port = str(40000 + os.getpid() % 10000)
        subprocess.run([os.path.join(PGBIN, "initdb"), "-D", self.dir, "-U", "postgres", "-A", "trust", "--locale=C", "-E", "UTF8"],
                       check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        opts = "-k %s -p %s -c listen_addresses=127.0.0.1 -c fsync=off -c ssl=on -c ssl_cert_file=%s -c ssl_key_file=%s" % (
            self.sock, self.port, cert, key)
        subprocess.run([os.path.join(PGBIN, "pg_ctl"), "-D", self.dir, "-l", os.path.join(WORK, "pg.log"), "-w", "-o", opts, "start"],
                       check=True, stdout=subprocess.DEVNULL)

    def rules(self):
        return psql(["-h", self.sock, "-p", self.port, "-U", "postgres", "-d", "postgres"],
                    "SELECT %s FROM pg_hba_file_rules ORDER BY line_number, rule_number" % COLUMNS)

    def admin(self, sql):
        return psql(["-h", self.sock, "-p", self.port, "-U", "postgres", "-d", "postgres"], sql)

    def reload(self):
        self.admin("SELECT pg_reload_conf()")
        time.sleep(0.5)

    def stop(self):
        subprocess.run([os.path.join(PGBIN, "pg_ctl"), "-D", self.dir, "-m", "immediate", "stop"],
                       stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)


class Msqld:
    def __init__(self, cert, key):
        self.dir = os.path.join(WORK, "data")
        self.p = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", "--data", self.dir, "--tls-cert", cert, "--tls-key", key],
                                  stdout=subprocess.PIPE, stderr=open(os.path.join(WORK, "msqld.log"), "w"), text=True)
        line = self.p.stdout.readline()
        if "listening on" not in line:
            sys.stderr.write("msqld did not start: %r %s\n" % (line, open(os.path.join(WORK, "msqld.log")).read()))
            sys.exit(1)
        self.port = line.split("127.0.0.1:")[1].split(",")[0]

    def rules(self):
        return psql(["-h", "127.0.0.1", "-p", self.port, "-U", "postgres", "-d", "postgres"],
                    "SELECT %s FROM pg_hba_file_rules ORDER BY line_number, rule_number" % COLUMNS)

    def admin(self, sql):
        return psql(["-h", "127.0.0.1", "-p", self.port, "-U", "postgres", "-d", "postgres"], sql)

    def reload(self):
        self.p.send_signal(signal.SIGHUP)
        time.sleep(0.5)

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        self.p.wait(timeout=60)


def write_case(base, text, extra):
    open(os.path.join(base, "pg_hba.conf"), "w", newline="").write(text)
    for name, body in extra.items():
        path = os.path.join(base, name)
        os.makedirs(os.path.dirname(path), exist_ok=True)
        if os.path.islink(path) or os.path.isfile(path):
            os.remove(path)
        if body is None:
            continue
        if isinstance(body, tuple) and body[0] == "symlink":
            os.symlink(body[1], path)
        elif isinstance(body, tuple) and body[0] == "dir":
            os.makedirs(path, exist_ok=True)
        else:
            open(path, "w", newline="").write(body)


# The handwritten attacks: (text, {included file: body}).
CASES = [
    ("host all all 127.0.0.1/32 trust\n", {}),
    ("host all all 127.0.0.1/32\n", {}),
    ("host all all\n", {}),
    ("host\n", {}),
    ("hostx all all 127.0.0.1/32 trust\n", {}),
    ("host all all 127.0.0.1/33 trust\n", {}),
    ("host all all 127.0.0.1/-1 trust\n", {}),
    ("host all all 127.0.0.1/ trust\n", {}),
    ("host all all 256.0.0.1/32 trust\n", {}),
    ("host all all 127.0.0.1 255.255.255.0 trust\n", {}),
    ("host all all 127.0.0.1 255.0.255.0 trust\n", {}),
    ("host all all 127.0.0.1 ::1 trust\n", {}),
    ("host all all ::1/128 trust\n", {}),
    ("host all all ::1/129 trust\n", {}),
    ("host all all fe80::1%eth0/64 trust\n", {}),
    ("host all all 0.0.0.0/0 trust\n", {}),
    ("host all all all trust\n", {}),
    ("host all all samehost trust\nhost all all samenet trust\n", {}),
    ("host all all \"all\" trust\n", {}),
    ("host all all 127.0.0.1/32 nosuchmethod\n", {}),
    ("host all all 127.0.0.1/32 trust nosuchoption=1\n", {}),
    ("host all all 127.0.0.1/32 trust clientcert=verify-full\n", {}),
    ("hostssl all all 127.0.0.1/32 cert clientcert=verify-ca\n", {}),
    ("host all all 127.0.0.1/32 ident\nhost all all 127.0.0.1/32 peer\nhost all all 127.0.0.1/32 ldap\n", {}),
    ("host all all 127.0.0.1/32 md5 x\n", {}),
    ("host all all 127.0.0.1/32 scram-sha-256 map=foo\n", {}),
    ("local all all trust\n", {}),
    ("hostgssenc all all 127.0.0.1/32 trust\nhostnogssenc all all 127.0.0.1/32 trust\n", {}),
    ("hostnossl all all 127.0.0.1/32 reject\nhostssl all all ::1/128 password\n", {}),
    ("host \"all\" \"all\" 127.0.0.1/32 trust\n", {}),
    ("host \"sameuser\",samerole,\"replication\" all 127.0.0.1/32 trust\n", {}),
    ("host a,b,,c all 127.0.0.1/32 trust\n", {}),
    ("host a, b all 127.0.0.1/32 trust\n", {}),
    ("host a ,b all 127.0.0.1/32 trust\n", {}),
    ("host all +staff,-x,+ 127.0.0.1/32 trust\n", {}),
    ("host all \"+staff\" 127.0.0.1/32 trust\n", {}),
    ("host /^app.*$ /^u[0-9]+$ 127.0.0.1/32 trust\n", {}),
    ("host \"/^app\" all 127.0.0.1/32 trust\n", {}),
    ("host /( all 127.0.0.1/32 trust\n", {}),
    ("host all /[ 127.0.0.1/32 trust\n", {}),
    ("host all all 127.0.0.1/32 trust # a comment\n# only a comment\n\n   \n", {}),
    ("host all all 127.0.0.1/32 \\\n trust\n", {}),
    ("host all all \\\n\\\n 127.0.0.1/32 trust\n", {}),
    ("host all all 127.0.0.1/32 trust \\\n", {}),
    ("host all all 127.0.0.1/32 tru\\\nst\n", {}),
    ("host \"unterminated all 127.0.0.1/32 trust\n", {}),
    ("host \"a\"\"b\" all 127.0.0.1/32 trust\n", {}),
    ("host \"a b\" all 127.0.0.1/32 trust\n", {}),
    ("host a\"b\" all 127.0.0.1/32 trust\n", {}),
    ("host\tall\tall\t127.0.0.1/32\ttrust\n", {}),
    ("host all all 127.0.0.1/32 trust", {}),
    ("host all all 127.0.0.1/32 trust\r\n", {}),
    ("host all @users.txt 127.0.0.1/32 trust\n", {"users.txt": "alice, bob\n# c\ncarol \"dave\"\n"}),
    ("host @dbs all 127.0.0.1/32 trust\n", {"dbs": "app,\"x y\"\n"}),
    ("host all @missing.txt 127.0.0.1/32 trust\n", {"missing.txt": None}),
    ("host all @nested.txt 127.0.0.1/32 trust\n", {"nested.txt": "@users.txt\n", "users.txt": "alice\n"}),
    ("include extra.conf\nhost all all 127.0.0.1/32 trust\n", {"extra.conf": "host app all 127.0.0.1/32 reject\n"}),
    ("include nosuch.conf\n", {"nosuch.conf": None}),
    ("include_if_exists nosuch.conf\nhost all all 127.0.0.1/32 trust\n", {"nosuch.conf": None}),
    ("include loop.conf\n", {"loop.conf": "include pg_hba.conf\n"}),
    ("include self1.conf\n", {"self1.conf": "include self1.conf\n"}),
    ("include_dir conf.d\n", {"conf.d/a.conf": "host a all 127.0.0.1/32 trust\n", "conf.d/b.conf": "host b all 127.0.0.1/32 trust\n",
                              "conf.d/.hidden.conf": "host h all 127.0.0.1/32 trust\n", "conf.d/c.txt": "host c all 127.0.0.1/32 trust\n"}),
    ("include_dir nosuchdir\n", {}),
    ("include\n", {}),
    ("include a.conf b.conf\n", {"a.conf": "host a all 127.0.0.1/32 trust\n"}),
    ("include \"spaced name.conf\"\n", {"spaced name.conf": "host s all 127.0.0.1/32 trust\n"}),
    ("include extra2.conf\n", {"extra2.conf": "host all all 127.0.0.1/32 trust bad=1\nhost\n"}),
    ("host all all 127.0.0.1/32 trust\n" * 3 + "host all all 10.0.0.0/8 reject\n", {}),
    ("host replication all 127.0.0.1/32 trust\n", {}),
    ("host all all 127.0.0.1/32 password\nhost all all 127.0.0.1/32 md5\nhost all all 127.0.0.1/32 scram-sha-256\n", {}),
    ("host all all 127.0.0.1/32 reject extra\n", {}),
    ("host all all 127.0.0.1/32 trust include_realm=0\n", {}),
    ("HOST ALL ALL 127.0.0.1/32 TRUST\n", {}),
    ("host All all 127.0.0.1/32 trust\n", {}),
    ("host all all 127.0.0.1/32 \"trust\"\n", {}),
    ("host all all \"127.0.0.1/32\" trust\n", {}),
    ("host all all localhost trust\n", {}),
    ("host all all .example.com trust\n", {}),
    ("host all all 127.1/32 trust\n", {}),
    ("host all all 127.0.0.1/032 trust\n", {}),
    ("host all all 1.2.3.4/24 trust\n", {}),
    ("host all all ::ffff:127.0.0.1/128 trust\n", {}),
    ("host all all 127.0.0.1 255.255.255.255 255.255.255.0 trust\n", {}),
    ("host all all 127.0.0.1 255.255.255.256 trust\n", {}),
    # Regexes PostgreSQL's ARE takes and ECMAScript's does not, or reads otherwise.
    ("host /(?i)^APP$ /^\\m all trust\nhost ***=a.b all all trust\nhost /[[:<:]]a all all trust\nhost /a{,3} all all trust\n", {}),
    ("host /\\ all all trust\nhost /a)b all all trust\nhost /(?z)x all all trust\n", {}),
    # Files that are no files: a directory included, a dangling symlink and
    # a directory named *.conf in include_dir's, an @file of itself.
    ("include sub\n", {"sub": ("dir",)}),
    ("include_if_exists sub\nhost all all all trust\n", {"sub": ("dir",)}),
    ("include_dir d2\n", {"d2/a.conf": "host a all all trust\n", "d2/z.conf": ("symlink", "nowhere")}),
    ("include_dir d3\n", {"d3/a.conf": "host a all all trust\n", "d3/sub.conf": ("dir",), "d3/.conf": "host x all all trust\n"}),
    ("include_dir d4\n", {"d4/a.conf": "include ../pg_hba.conf\n"}),
    ("host all @self all trust\n", {"self": "@self\n"}),
    ("host all @l1 all trust\n", {"l1": "a @l2\n", "l2": "b, \"c d\"\n# x\nhost x\n"}),
    ("host all @bad all trust\n", {"bad": "\"open\n"}),
    ("host all @inc all trust\n", {"inc": "include l2\n", "l2": "x y\n"}),
    # Bytes: NUL in a line, CR alone, a long line, quotes around blanks.
    ("host all all all tr\0ust\nhost all all all trust\n", {}),
    ("host all all all trust\rhost all all all reject\n", {}),
    ("host " + ",".join("d%d" % i for i in range(20000)) + " all all trust\n", {}),
    ("host \"a\tb\",\"\" \"\"\"\" all trust\n", {}),
    ("host all all 127.0.0.1/32 trust\\\n\\\n\\\n", {}),
    ("\\\nhost all all all trust\n", {}),
    ("host all all all trust \\\r\nreject\n", {}),
    ("\"include\" extra.conf\n", {"extra.conf": "host all all all trust\n"}),
    ("include extra.conf,more.conf\n", {"extra.conf": "host all all all trust\n"}),
]

TOKENS = ["host", "hostssl", "hostnossl", "local", "all", "sameuser", "samerole", "replication", "app", "\"q w\"", "+r", "/^x",
          "127.0.0.1/32", "::1/128", "10.0.0.0", "255.0.0.0", "samenet", "trust", "reject", "md5", "password",
          "scram-sha-256", "cert", "clientcert=verify-ca", "a=b", ",", "\"", "#", "\\", "@f", "include", "x,y", "\t", " "]


def random_case(rnd):
    lines = []
    for _ in range(rnd.randrange(1, 6)):
        lines.append(" ".join(rnd.choice(TOKENS) for _ in range(rnd.randrange(1, 9))))
    return "\n".join(lines) + ("\n" if rnd.random() < 0.8 else ""), {"f": "u1,u2\n"}


def normalize(text, base):
    return text.replace(base, "DIR")


# msqld's own refusals (docs/msqld-cluster-design.md, CL6) and its rules
# that never match: a row PostgreSQL takes as a rule, msqld shows with them.
KNOWN = ("host names are not supported", "not supported by this build", "local connections are not supported",
         "clientcert is not supported", "clientname is not supported")


def known_difference(a, b):
    """Rows of one line: PostgreSQL's a rule, msqld's one of KNOWN."""
    ra, rb = a.split("\n"), b.split("\n")
    if len(ra) != len(rb):
        return False
    for x, y in zip(ra, rb):
        if x == y:
            continue
        if x.split("|")[1] == "" or not any(k in y for k in KNOWN):
            return False
    return True


# The second part: logins under random rules, PostgreSQL's outcome and
# msqld's (check_hba: the first rule whose type, address, database and user
# match; its method). Both have the same roles and databases; PostgreSQL's
# file starts with a local line for its administration, msqld's the same
# line (a rule that matches nothing there).
USERS = ["alice", "bob", "x1", "staff"]
DATABASES = ["app", "alice", "staff", "x1db", "postgres"]
SETUP = ["CREATE ROLE staff LOGIN", "CREATE ROLE alice LOGIN IN ROLE staff", "CREATE ROLE bob LOGIN", "CREATE ROLE x1 LOGIN"] + \
        ["CREATE DATABASE %s" % d for d in DATABASES if d != "postgres"]
DB_TOKENS = ["all", "sameuser", "samerole", "samegroup", "app", "\"all\"", "al\"l\"", "/^a", "\"/^a\"", "/^(st|x)", "/p$",
             "replication", "app,staff", "/[[:digit:]]", "/^\\w+db$", "@dbs", "\"app\"", "APP", "/^A"]
USER_TOKENS = ["all", "+staff", "\"+staff\"", "alice", "/^x\\d$", "/^(a|b)", "bob,x1", "\"all\"", "+", "/[[:upper:]]",
               "/^.{3}$", "@users", "+alice", "/(?:li)", "/^\\m"]
ADDRESSES = ["127.0.0.1/32", "127.0.0.0/8", "10.0.0.0/8", "all", "samehost", "samenet", "127.0.0.1 255.255.255.255",
             "127.0.0.2 255.255.255.255", "::1/128", "127.1/32", "0.0.0.0/0", "127.0.0.1/0", "127.0.0.1 0.0.0.0"]
METHODS = ["trust", "trust", "reject", "md5", "scram-sha-256", "password"]
TYPES = ["host", "host", "hostnossl", "hostssl", "hostnogssenc"]


def login(port, user, db, sslmode="disable"):
    e = env()
    e.update({"PGSSLMODE": sslmode, "PGGSSENCMODE": "disable"})
    p = subprocess.run([PSQL, "-X", "-w", "-A", "-t", "-h", "127.0.0.1", "-p", port, "-U", user, "-d", db, "-c", "SELECT 1"],
                       capture_output=True, text=True, env=e, timeout=60)
    if p.returncode == 0:
        return "ok"
    msg = p.stderr.strip().splitlines()[0] if p.stderr.strip() else "rc %d" % p.returncode
    if "failed: " in msg:
        msg = msg.split("failed: ", 1)[1]
    return msg.replace("FATAL:  ", "")


def logins(pg, ms):
    for sql in SETUP:
        pg.admin(sql)
        ms.admin(sql)
    rnd = random.Random(1214)
    differ = 0
    files = 0
    for n in range(30):
        lines = ["local all all trust"]
        for _ in range(rnd.randrange(1, 5)):
            lines.append(" ".join([rnd.choice(TYPES), rnd.choice(DB_TOKENS), rnd.choice(USER_TOKENS), rnd.choice(ADDRESSES),
                                   rnd.choice(METHODS)]))
        text = "\n".join(lines) + "\n"
        extra = {"dbs": "app staff\n", "users": "\"alice\", x1\n"}
        write_case(pg.dir, text, extra)
        write_case(ms.dir, text, extra)
        pg.reload()
        ms.reload()
        files += 1
        for user in USERS:
            for db in DATABASES:
                for mode in ("disable", "require"):
                    a, b = login(pg.port, user, db, mode), login(ms.port, user, db, mode)
                    if a != b:
                        differ += 1
                        if differ <= 30:
                            sys.stderr.write("=== login %s@%s sslmode=%s differs under\n%s--- postgresql: %s\n--- msqld:      %s\n" %
                                             (user, db, mode, text, a, b))
    print("hba login files: %d, logins: %d, differing: %d" % (files, files * len(USERS) * len(DATABASES) * 2, differ))
    return differ


# The third part, msqld's alone: logins while pg_hba.conf changes under
# SIGHUP between two rule sets and a file with an error (not taken: the rules
# before stay). x1 is refused by both sets and let in by the bad file's
# first line; alice by one set only.
RULES_A = "host all alice 127.0.0.1/32 trust\nhost all all all reject\n"
RULES_B = "host all bob 127.0.0.1/32 trust\nhost all all all reject\n"
RULES_BAD = "host all all all trust\nhost all all all trust bad=1\n"


def reload_race(ms):
    import threading
    stop = threading.Event()
    bad = []
    counts = {}

    def flip():
        rnd = random.Random(1215)
        while not stop.is_set():
            text = rnd.choice([RULES_A, RULES_B, RULES_BAD])
            tmp = os.path.join(ms.dir, "pg_hba.conf.tmp")
            open(tmp, "w").write(text)
            os.replace(tmp, os.path.join(ms.dir, "pg_hba.conf"))   # a reader sees one file or the other
            ms.p.send_signal(signal.SIGHUP)
            time.sleep(rnd.uniform(0.0, 0.05))

    def log_in(user):
        while not stop.is_set():
            r = login(ms.port, user, "app", "require" if user == "alice" else "disable")
            key = (user, "ok" if r == "ok" else "rejects" if "rejects" in r else r)
            counts[key] = counts.get(key, 0) + 1
            if user == "x1" and r == "ok":
                bad.append("x1 let in")
            if r not in ("ok",) and "pg_hba.conf rejects connection" not in r:
                bad.append("%s: %s" % (user, r))

    write_case(ms.dir, RULES_A, {})
    ms.reload()
    threads = [threading.Thread(target=flip)] + [threading.Thread(target=log_in, args=(u,)) for u in ("alice", "bob", "x1", "x1")]
    [t.start() for t in threads]
    time.sleep(10)
    stop.set()
    [t.join() for t in threads]
    print("hba reload race: %s" % sorted(counts.items()))
    for b in bad[:10]:
        sys.stderr.write("reload race: %s\n" % b)
    if not counts.get(("alice", "ok")) or not counts.get(("alice", "rejects")):
        bad.append("alice saw one rule set only")
    return len(bad)


def main():
    shutil.rmtree(WORK, ignore_errors=True)
    os.makedirs(WORK)
    cert, key = make_cert()
    pg = Pg(cert, key)
    ms = Msqld(cert, key)
    pg_good = open(os.path.join(pg.dir, "pg_hba.conf")).read()
    try:
        cases = list(CASES)
        rnd = random.Random(1213)
        cases += [random_case(rnd) for _ in range(300)]
        differ = 0
        known = 0
        for i, (text, extra) in enumerate(cases):
            write_case(pg.dir, text, extra)
            write_case(ms.dir, text, extra)
            a = normalize(pg.rules(), pg.dir)
            b = normalize(ms.rules(), ms.dir)
            if a != b and known_difference(a, b):
                known += 1
            elif a != b:
                differ += 1
                if differ <= 40:
                    sys.stderr.write("=== case %d differs\n%s--- postgresql\n%s\n--- msqld\n%s\n" % (i, text, a, b))
        print("hba cases: %d, differing: %d, known differences: %d" % (len(cases), differ, known))
        if differ:
            failures.append(differ)
        if logins(pg, ms):
            failures.append("logins")
        if reload_race(ms):
            failures.append("reload race")
    finally:
        open(os.path.join(pg.dir, "pg_hba.conf"), "w").write(pg_good)
        os.remove(os.path.join(ms.dir, "pg_hba.conf")) if os.path.exists(os.path.join(ms.dir, "pg_hba.conf")) else None
        ms.stop()
        pg.stop()
    if failures:
        sys.exit(1)
    print("hbadiff: ok")


main()
