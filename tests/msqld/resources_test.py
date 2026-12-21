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

# msqld at the limits of its process (docs/system-review.md, X-R7):
#  - descriptors (RLIMIT_NOFILE 128): connections past it wait in the backlog;
#    a statement that needs a file fails with 53000 and the server stays up;
#    once descriptors are freed the same session and new ones work (the
#    acceptor had ended at EMFILE; a thread's read context threw and the
#    server terminated);
#  - --max-connections: one more is refused with 53300; SHOW max_connections;
#  - RLIMIT_FSIZE: a spill and the store's growth past it fail with their
#    errors and the session goes on (SIGXFSZ had killed the server).
#
#   resources_test.py MSQLD WORKDIR

import os
import resource
import shutil
import socket
import subprocess
import sys
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_resources_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of, PgError = _ns["Client"], _ns["rows_of"], _ns["PgError"]
shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)
failures = []


def check(ok, what):
    if not ok:
        failures.append(what)
        print("FAILED:", what, flush=True)


def start(name, args, limits=()):
    def pre():
        for r, v in limits:
            resource.setrlimit(r, (v, v))
    p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--data", os.path.join(WORK, name), *args], stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, text=True, env=dict(os.environ, TMPDIR=WORK), preexec_fn=pre)
    return p, int(p.stdout.readline().split("127.0.0.1:")[1].split(",")[0])


def stop(p):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=60)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait()
    return p.returncode


def client(port):
    return Client(port, user="postgres", params={"database": "postgres"})


def code(c, sql):
    res, err = c.query(sql)
    return err.fields.get("C") if err else rows_of(res)


SPILL = "SELECT count(*) FROM (SELECT x FROM generate_series(1, 300000) x ORDER BY md5(x::text)) s"

# Descriptors.
socket.setdefaulttimeout(3)
p, port = start("fd", ["--threads", "2", "--max-connections", "1000"], [(resource.RLIMIT_NOFILE, 128)])
sessions, refused = [], 0
while refused < 2 and len(sessions) < 200:
    try:
        sessions.append(client(port))
    except (OSError, EOFError):
        refused += 1
check(100 < len(sessions) < 128, "sessions at 128 descriptors: %d" % len(sessions))
socket.setdefaulttimeout(60)
first = sessions[0]
first.query("SET work_mem = '64kB'")
check(code(first, SPILL) == "53000", "a statement at the limit: %s" % code(first, SPILL))
check(p.poll() is None, "the server ended at the limit of descriptors")
for c in sessions[40:]:
    c.sock.close()
time.sleep(1)
check(code(first, SPILL) == [["300000"]], "the session after descriptors were freed")
try:
    check(code(client(port), "SELECT 1") == [["1"]], "a new session after descriptors were freed")
except (OSError, EOFError) as e:
    check(False, "no new session after descriptors were freed: %s" % e)
for c in sessions[:40]:
    c.sock.close()
check(stop(p) == 0, "the server's exit code")

# max_connections.
p, port = start("max", ["--max-connections", "3"])
three = [client(port) for _ in range(3)]
check(code(three[0], "SHOW max_connections") == [["3"]], "SHOW max_connections")
try:
    client(port)
    check(False, "a fourth session past --max-connections 3")
except PgError as e:
    check(e.code == "53300", "the fourth's error: %s %s" % (e.code, e))
three[2].terminate()
time.sleep(0.5)
check(code(client(port), "SELECT 1") == [["1"]], "a session after one left")
check(stop(p) == 0, "the server's exit code")

# RLIMIT_FSIZE.
p, port = start("fsize", [], [(resource.RLIMIT_FSIZE, 8 << 20)])
c = client(port)
c.query("SET work_mem = '64kB'")
check(code(c, "SELECT count(*) FROM (SELECT x, md5(x::text) FROM generate_series(1, 2000000) x ORDER BY 2) s") == "58030",
      "a spill past RLIMIT_FSIZE")
check(code(c, "CREATE TABLE big AS SELECT x, repeat(md5(x::text), 10) FROM generate_series(1, 200000) x") == "58030",
      "the store's growth past RLIMIT_FSIZE")
check(code(c, "SELECT 1") == [["1"]], "the session after the errors")
check(stop(p) == 0, "the server's exit code (SIGXFSZ ignored)")

if failures:
    sys.exit(1)
shutil.rmtree(WORK, ignore_errors=True)
print("ok")
