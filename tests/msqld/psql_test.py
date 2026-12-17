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

# psql against msqld (docs/msql-design.md, M-c): psql runs SCRIPT on an
# in-memory msqld; its stdout must be PostgreSQL's (EXPECTED, written by
# psql against PostgreSQL: tests/msql/psql-oracle.sh).
#
#   psql_test.py MSQLD PSQL SCRIPT EXPECTED

import difflib
import os
import signal
import subprocess
import sys

msqld, psql, script, expected = sys.argv[1:5]
p = subprocess.Popen([msqld, "--superuser-for-unknown", "--listen", "127.0.0.1:0"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
line = p.stdout.readline()
port = line.split("127.0.0.1:")[1].split(",")[0]
try:
    env = dict(os.environ, PGPASSWORD="", PGSSLMODE="disable", PGCONNECT_TIMEOUT="10")
    env.pop("PGSERVICE", None)
    r = subprocess.run([psql, "-X", "-h", "127.0.0.1", "-p", port, "-U", "tester", "-d", "db", "-f", script],
                       capture_output=True, text=True, env=env, timeout=120)
finally:
    p.send_signal(signal.SIGTERM)
    p.wait(timeout=30)
want = open(expected).read()
if r.stdout != want:
    sys.stderr.write("".join(difflib.unified_diff(want.splitlines(True), r.stdout.splitlines(True), "postgresql", "msqld")))
    sys.stderr.write("--- psql's stderr\n" + r.stderr)
    sys.exit(1)
print("ok")
