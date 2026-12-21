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

# matrix.tsv read (docs/sql-testing-plan.md, V4).


def read_matrix(path):
    """[(number from 1, type, SQL expression)]."""
    out = []
    for ln in open(path, encoding="utf-8"):
        ln = ln.rstrip("\n")
        if not ln or ln.startswith("#"):
            continue
        typ, lit = ln.split("\t", 1)
        out.append((len(out) + 1, typ, lit))
    return out


def table_types(rows):
    """[(type, [(number, expression)])]: a table per run of one type."""
    out = []
    for i, typ, lit in rows:
        if not out or out[-1][0] != typ:
            out.append((typ, []))
        out[-1][1].append((i, lit))
    return out
