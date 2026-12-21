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
# T-R7 (docs/session-store-review.md): the spilling operators against those in
# memory. A seed makes 30 queries of them (aggregates with DISTINCT and ORDER
# BY, windows with and without PARTITION BY, joins of every kind on skewed keys,
# set operations, DISTINCT ON, IN and EXISTS subqueries, sorts under LIMIT,
# recursive CTEs) over two tables of 4,000 rows with NULLs, one key on many rows
# and numerics equal in other scales; msql runs them at work_mem 1GB and at 64kB,
# and the results are compared as multisets (as lists under a total ORDER BY).
# Equal numerics of other scales count as equal where a group or a set picks one
# (sqldiff's scale_free).
#
#   spilldiff.py --msql PATH [--seeds A:B]
#
# Exit status 1 when a query differs.
import argparse
import decimal
import os
import re
import random
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import sqldiff  # noqa: E402

SETUP = """
CREATE TABLE t1 AS SELECT g AS id, CASE WHEN g % 13 = 0 THEN NULL WHEN g % 5 = 0 THEN 7 ELSE g % 300 END AS a,
  g % 17 AS b, CASE WHEN g % 11 = 0 THEN NULL ELSE md5((g % 900)::text) END AS c,
  CASE g % 4 WHEN 0 THEN 1.0 WHEN 1 THEN 1.00 ELSE (g % 70)::numeric / 8 END AS d,
  CASE WHEN g % 9 = 0 THEN NULL ELSE (g % 50)::float8 / 3 END AS e FROM generate_series(1, 4000) g;
CREATE TABLE t2 AS SELECT g AS id, CASE WHEN g % 7 = 0 THEN NULL WHEN g % 3 = 0 THEN 7 ELSE g % 500 END AS a,
  g % 23 AS b, CASE WHEN g % 19 = 0 THEN NULL ELSE md5((g % 1300)::text) END AS c,
  ((g % 90)::numeric / 4) AS d, (g % 40)::float8 / 7 AS e FROM generate_series(1, 4000) g;
"""
def gen(r):
    T = ["t1", "t2"]
    cols = ["a", "b", "c", "d", "id"]
    def col(x="x"): return "%s.%s" % (x, r.choice(cols))
    def src():
        k = r.random()
        t = r.choice(T)
        if k < 0.5: return "%s x" % t
        if k < 0.7:
            u = r.choice(T); kind = r.choice(["JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN"])
            key = r.choice(["a", "b", "c"])
            extra = r.choice(["", " AND y.id %% %d <> 0" % r.randint(2, 5)])
            return "(SELECT coalesce(x.id, 0) * 10000 + coalesce(y.id, 0) AS id, x.a, y.b, coalesce(x.c, y.c) AS c, x.d FROM %s x %s %s y ON x.%s = y.%s%s) x" % (t, kind, u, key, key, extra)
        if k < 0.85:
            op = r.choice(["UNION", "UNION ALL", "INTERSECT", "INTERSECT ALL", "EXCEPT", "EXCEPT ALL"])
            return "(SELECT id %% 2000 AS id, a, b, c, d FROM t1 %s SELECT id %% 2000, a, b, c, d FROM t2) x" % op
        return "(SELECT DISTINCT ON (a) id, a, b, c, d FROM %s ORDER BY a, id) x" % t
    k = r.random()
    s = src()
    if k < 0.25:
        aggs = r.sample(["count(*)", "count(DISTINCT x.c)", "sum(DISTINCT x.b)", "avg(DISTINCT x.d)", "max(x.c)",
                         "md5(string_agg(x.c, ',' ORDER BY x.c, x.id))", "md5(string_agg(DISTINCT x.c, ','))",
                         "md5(array_agg(x.id ORDER BY x.d DESC, x.id)::text)", "count(DISTINCT (x.a, x.b))",
                         "md5(json_agg(DISTINCT x.b)::text)"], 3)
        g = r.choice(["x.a", "x.b", "x.c", "x.a, x.b", "x.d"])
        return "SELECT %s, %s FROM %s GROUP BY %s" % (g, ", ".join(aggs), s, g), False
    if k < 0.5:
        p = r.choice(["", "PARTITION BY x.a ", "PARTITION BY x.b ", "PARTITION BY x.c "])
        o = "x.id, x.a, x.b, x.c, x.d"
        fs = r.sample(["row_number() OVER (%sORDER BY %s)" % (p, o), "rank() OVER (%sORDER BY x.c)" % p,
                       "sum(x.b) OVER (%sORDER BY %s ROWS 3 PRECEDING)" % (p, o), "lag(x.c, 2) OVER (%sORDER BY %s)" % (p, o),
                       "count(*) OVER (%s)" % p, "max(x.d) OVER (%sORDER BY %s)" % (p, o), "lead(x.id) OVER (%sORDER BY %s)" % (p, o),
                       "ntile(5) OVER (%sORDER BY %s)" % (p, o), "first_value(x.c) OVER (PARTITION BY x.b ORDER BY %s)" % o,
                       "dense_rank() OVER (ORDER BY x.a)"], 2)
        return "SELECT x.id, %s FROM %s" % (", ".join(fs), s), False
    if k < 0.65:
        lim = r.choice(["", " LIMIT %d" % r.randint(1, 3000), " LIMIT %d OFFSET %d" % (r.randint(1, 500), r.randint(0, 3000))])
        return "SELECT x.id, x.a, x.c FROM %s ORDER BY x.c DESC NULLS LAST, x.a, x.id%s" % (s, lim), True
    if k < 0.8:
        sub = r.choice(["SELECT a FROM t2 WHERE b < %d" % r.randint(1, 23), "SELECT c FROM t2", "SELECT a FROM t1 WHERE c IS NULL"])
        c = "x.c" if "c FROM" in sub else "x.a"
        neg = r.choice(["", "NOT "])
        return "SELECT count(*), sum(x.id) FROM %s WHERE %s %sIN (%s)" % (s, c, neg, sub), False
    if k < 0.9:
        return ("SELECT count(*), max(x.id) FROM %s WHERE EXISTS (SELECT 1 FROM t2 y WHERE y.a = x.a AND y.b <> x.b)" % s), False
    d = r.randint(50, 400)
    return ("WITH RECURSIVE r(n, c) AS (SELECT 1, md5('x') UNION %s SELECT n + 1, md5(c) FROM r WHERE n < %d) "
            "SELECT count(*), max(c) FROM r" % (r.choice(["", "ALL"]), d * 10)), False

LONG = re.compile(r"-?\d+\.\d{13,}")


def rounded(rows):
    # The digits of a quotient follow its operands' scales: avg(DISTINCT d) of a
    # set holding 1.0 or 1.00 (the one a set kept) gives 16 or 20 of them.
    return [LONG.sub(lambda m: str(decimal.Decimal(m.group(0)).quantize(decimal.Decimal("1e-12"))), r) for r in rows]


def run(msql, wm, qs):
    script = SETUP + "SET work_mem = '%s';\nSET statement_timeout = '60s';\n" % wm
    for i, q in enumerate(qs):
        script += "\\echo @@Q %d\n%s;\n" % (i, q)
    p = subprocess.run([msql, "-X", "-q", "-A", "-t"], input=script, capture_output=True, text=True, timeout=3000)
    res, cur = {}, None
    for line in (p.stdout + "\n" + p.stderr).splitlines():
        if line.startswith("@@Q "):
            cur = int(line[4:])
            res[cur] = []
            continue
        if cur is not None:
            res[cur].append(line)
    return res


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--msql", required=True)
    ap.add_argument("--seeds", default="1:3")
    ap.add_argument("--show", type=int, default=5)
    a = ap.parse_args()
    lo, hi = (int(x) for x in a.seeds.split(":"))
    tot = {"queries": 0, "equal": 0, "errors": 0, "different": 0}
    shown = 0
    for seed in range(lo, hi + 1):
        r = random.Random(seed)
        qs = [gen(r) for _ in range(30)]
        big, small = run(a.msql, "1GB", [q for q, _ in qs]), run(a.msql, "64kB", [q for q, _ in qs])
        for i, (q, ordered) in enumerate(qs):
            tot["queries"] += 1
            x, y = big.get(i, ["<not run>"]), small.get(i, ["<not run>"])
            ex, ey = [l for l in x if "ERROR" in l], [l for l in y if "ERROR" in l]
            if ex or ey:
                tot["errors"] += 1
                if ex == ey:
                    continue
            else:
                if sqldiff.DEDUP.search(q):
                    x, y = rounded(sqldiff.scale_free(x)), rounded(sqldiff.scale_free(y))
                if (x == y) if ordered else (sorted(x) == sorted(y)):
                    tot["equal"] += 1
                    continue
            tot["different"] += 1
            if shown < a.show:
                shown += 1
                print("=== seed %d\n%s\n--- 1GB (%d lines)\n%s\n--- 64kB (%d lines)\n%s" %
                      (seed, q, len(x), "\n".join(x[:5]), len(y), "\n".join(y[:5])))
    print("seeds %s: %d queries, %d equal, %d errors (the same on both), %d different" %
          (a.seeds, tot["queries"], tot["equal"], tot["errors"], tot["different"]))
    return 1 if tot["different"] else 0


if __name__ == "__main__":
    sys.exit(main())
