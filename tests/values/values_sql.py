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

# V4's shell clients (docs/sql-testing-plan.md): psql or msql runs a script of
# matrix.tsv's values: each written as a literal, shown as psql shows it
# (aligned), written again through its text (x::text::type) and compared on
# the server. The output as values.py's lines.
#
#   values_sql.py EXE MATRIX SCRIPT [remote|embedded]
#
# remote: the server of the PG* variables; embedded: msql's database in memory.

import hashlib
import os
import re
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from matrix import read_matrix, table_types  # noqa: E402

EXE, MATRIX, SCRIPT = sys.argv[1:4]
MODE = sys.argv[4] if len(sys.argv) > 4 else "remote"
MARK = "@@ "


def make_script():
    out = ["\\set VERBOSITY sqlstate", "\\pset null '<null>'"]

    def mark(key):
        out.append("\\echo '%s%s'" % (MARK, key))

    for k, (typ, values) in enumerate(table_types(read_matrix(MATRIX))):
        mark("%s create" % typ)
        out.append("CREATE TABLE v%d(id int, x %s);" % (k, typ))
        out.append("CREATE TABLE w%d(id int, x %s);" % (k, typ))
        for i, lit in values:
            key = "#%d %s" % (i, typ)
            mark(key + " in")
            out.append("INSERT INTO v%d VALUES (%d, %s);" % (k, i, lit))
            mark(key + " out")
            out.append("SELECT x FROM v%d WHERE id = %d;" % (k, i))
            mark(key + " back")
            out.append("INSERT INTO w%d SELECT id, x::text::%s FROM v%d WHERE id = %d;" % (k, typ, k, i))
            out.append("SELECT CASE WHEN v.x::text IS NOT DISTINCT FROM w.x::text THEN 'same' ELSE w.x::text END "
                       "FROM v%d v JOIN w%d w ON v.id = w.id WHERE v.id = %d;" % (k, k, i))
    with open(SCRIPT, "w") as f:
        f.write("\n".join(out) + "\n")


def shown(text):
    text = re.sub(r"(?m)^psql:[^:\n]*:\d+: ", "", text).rstrip("\n")
    if len(text) > 200:
        return "len=%d sha1=%s" % (len(text), hashlib.sha1(text.encode()).hexdigest()[:16])
    return text.replace("\n", "⏎")


def main():
    make_script()
    cmd = [EXE, "-X", "-q", "-f", SCRIPT]
    if MODE == "remote":
        env = os.environ
        cmd += ["-h", env["PGHOST"], "-p", env["PGPORT"], "-U", env["PGUSER"], "-d", env["PGDATABASE"]]
    r = subprocess.run(cmd, capture_output=False, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=900)
    parts = r.stdout.split("\n" + MARK) if not r.stdout.startswith(MARK) else ("\n" + r.stdout).split("\n" + MARK)
    for part in parts[1:]:
        key, _, body = part.partition("\n")
        if key.endswith(" back"):
            # The INSERT's error, or the comparison's value (its table's lines
            # dropped).
            body = re.sub(r"(?s)^.*?-+\n *(.*?)\n\(1 row\)\n*$", r"\1", body).strip()
            body = body or "<no row>"
        print("%s: %s" % (key, shown(body) or "ok"))
    sys.exit(r.returncode)


main()
