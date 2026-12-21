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

# V6 (docs/sql-testing-plan.md): random differential queries. A seed makes a
# schema, its rows and queries (joins, subqueries, aggregates, windows, set
# operations, NULLs, expressions over the types); each query runs on msqld and on
# a temporary PostgreSQL cluster, and the results are compared as multisets (as
# lists under a total ORDER BY). Each query with a WHERE also gets SQLancer's
# ternary logic partitioning: its rows are those of WHERE p, WHERE NOT p and
# WHERE (p) IS NULL together, on msqld alone.
#
#   sqldiff.py [--seeds A:B] [--queries N] [--report FILE] [--show N]
#
# Exit status 1 when a query differs; the report lists each with both outputs.

import argparse
import os
import random
import re
import shutil
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "pgdiff"))
import pgdiff  # noqa: E402

TYPES = ["int4", "int8", "numeric", "text", "bool", "float8", "date", "int2", "varchar", "timestamp", "interval"]
NUMERIC = {"int4", "int8", "numeric", "float8"}


class Schema:
    def __init__(self, rnd):
        self.tables = []
        for t in range(rnd.randint(2, 4)):
            cols = [("k", "int4")]   # 1..n: a total order for row_number, lag, OFFSET
            for c in range(rnd.randint(2, 5)):
                cols.append(("c%d" % c, rnd.choice(TYPES)))
            self.tables.append(("t%d" % t, cols))


class Gen:
    def __init__(self, seed):
        self.rnd = random.Random(seed)
        self.schema = Schema(self.rnd)

    # ---- values

    def literal(self, ty):
        r = self.rnd
        if r.random() < 0.08:
            return "NULL::%s" % ty
        if ty == "int4":
            return str(r.choice([0, 1, 2, 3, -1, 7, 10, 100, -50, 2147483647]))
        if ty == "int8":
            return "%d::int8" % r.choice([0, 1, -2, 5, 1000, 9000000000])
        if ty == "numeric":
            return "%s::numeric" % r.choice(["0", "1.5", "-2.25", "10", "0.01", "123.456", "-0.5"])
        if ty == "float8":
            return "%s::float8" % r.choice(["0", "0.5", "-1.5", "2", "1e10", "-0.25", "'Infinity'", "'NaN'"])
        if ty == "text":
            return "'%s'" % r.choice(["", "a", "b", "ab", "abc", "B", "a b", "x%", "zz", "10"])
        if ty == "bool":
            return r.choice(["true", "false"])
        if ty == "date":
            return "date '%s'" % r.choice(["2020-01-01", "2020-02-29", "1999-12-31", "2024-06-15", "2000-01-01"])
        if ty == "int2":
            return "%d::int2" % r.choice([0, 1, -1, 7, 300, 32767])
        if ty == "varchar":
            return "'%s'::varchar" % r.choice(["", "a", "ab", "Ab", "b c", "zz"])
        if ty == "timestamp":
            return "timestamp '%s'" % r.choice(["2020-01-01 00:00:00", "2020-02-29 12:30:00", "1999-12-31 23:59:59.5",
                                                "2024-06-15 08:00:00", "2000-01-01 00:00:01"])
        if ty == "interval":
            return "interval '%s'" % r.choice(["1 day", "2 hours", "-3 days", "1 mon", "00:30:00", "1 year 2 mons", "0"])
        raise ValueError(ty)

    def value(self, ty):
        v = self.literal(ty)
        return "NULL" if v.startswith("NULL") or self.rnd.random() < 0.15 else v

    # ---- expressions over a scope: [(qualified column, type)]

    def column(self, scope, ty):
        cs = [c for c, t in scope if t == ty]
        return self.rnd.choice(cs) if cs else None

    def expr(self, scope, ty, depth=0):
        r = self.rnd
        c = self.column(scope, ty)
        if depth > 2 or r.random() < 0.35:
            if c and r.random() < 0.75:
                return c
            return self.literal(ty)
        k = r.random()
        if k < 0.1:
            return "COALESCE(%s, %s)" % (self.expr(scope, ty, depth + 1), self.expr(scope, ty, depth + 1))
        if k < 0.18:
            return "CASE WHEN %s THEN %s ELSE %s END" % (self.pred(scope, depth + 1), self.expr(scope, ty, depth + 1),
                                                       self.expr(scope, ty, depth + 1))
        if k < 0.22:
            return "NULLIF(%s, %s)" % (self.expr(scope, ty, depth + 1), self.expr(scope, ty, depth + 1))
        a = lambda: self.expr(scope, ty, depth + 1)  # noqa: E731
        if ty in ("int4", "int8"):
            return r.choice([
                lambda: "(%s + %s)" % (a(), a()),
                lambda: "(%s - %s)" % (a(), a()),
                lambda: "(%s * %s)" % (a(), self.literal(ty)),
                lambda: "(%s / %s)" % (a(), a()),
                lambda: "(%s %% %s)" % (a(), a()),
                lambda: "abs(%s)" % a(),
                lambda: "-%s" % a(),
                lambda: "length(%s)" % self.expr(scope, "text", depth + 1) if ty == "int4" else a(),
                lambda: "(%s)::%s" % (self.expr(scope, r.choice(["int4", "int8", "numeric", "int2"]), depth + 1), ty),
                lambda: "greatest(%s, %s)" % (a(), a()),
                lambda: "least(%s, %s, %s)" % (a(), a(), a()),
                lambda: "sign(%s)::%s" % (a(), ty),
                lambda: "strpos(%s, 'a')" % self.expr(scope, "text", depth + 1) if ty == "int4" else a(),
                lambda: "extract(%s FROM %s)::%s" % (r.choice(["year", "month", "day", "dow", "doy"]),
                                                     self.expr(scope, r.choice(["date", "timestamp"]), depth + 1), ty),
                lambda: "CASE %s WHEN %s THEN %s ELSE %s END" % (a(), self.literal(ty), a(), a()),
                lambda: "(%s - %s)" % (self.expr(scope, "date", depth + 1), self.expr(scope, "date", depth + 1)) if ty == "int4" else a(),
            ])()
        if ty == "numeric":
            return r.choice([
                lambda: "(%s + %s)" % (a(), a()),
                lambda: "(%s * %s)" % (a(), a()),
                lambda: "(%s / %s)" % (a(), a()),
                lambda: "round(%s, %d)" % (a(), r.randint(0, 2)),
                lambda: "trunc(%s)" % a(),
                lambda: "(%s)::numeric" % self.expr(scope, r.choice(["int4", "int8"]), depth + 1),
                lambda: "mod(%s, %s)" % (a(), a()),
                lambda: "ceil(%s)" % a(),
                lambda: "abs(%s)" % a(),
                lambda: "div(%s, %s)" % (a(), a()),
                lambda: "greatest(%s, %s)" % (a(), a()),
                lambda: "(%s)::numeric(6,1)" % a(),
                lambda: "extract(epoch FROM %s)" % self.expr(scope, "interval", depth + 1),
            ])()
        if ty == "float8":
            return r.choice([
                lambda: "(%s + %s)" % (a(), a()),
                lambda: "(%s - %s)" % (a(), a()),
                lambda: "(%s * 2)" % a(),
                lambda: "abs(%s)" % a(),
                lambda: "floor(%s)" % a(),
                lambda: "(%s)::float8" % self.expr(scope, "int4", depth + 1),
            ])()
        if ty == "text":
            return r.choice([
                lambda: "(%s || %s)" % (a(), a()),
                lambda: "upper(%s)" % a(),
                lambda: "lower(%s)" % a(),
                lambda: "substr(%s, %d, %d)" % (a(), r.randint(0, 3), r.randint(0, 3)),
                lambda: "(%s)::text" % self.expr(scope, r.choice(["int4", "int8", "bool", "date", "numeric"]), depth + 1),
                lambda: "replace(%s, 'a', 'x')" % a(),
                lambda: "trim(%s)" % a(),
                lambda: "lpad(%s, 4, '*')" % a(),
                lambda: "split_part(%s, ' ', %d)" % (a(), r.randint(1, 2)),
                lambda: "left(%s, %d)" % (a(), r.randint(-1, 2)),
                lambda: "concat(%s, %s, %s)" % (a(), self.expr(scope, r.choice(TYPES[:3]), depth + 1), a()),
                lambda: "concat_ws('-', %s, %s)" % (a(), a()),
                lambda: "initcap(%s)" % a(),
                lambda: "reverse(%s)" % a(),
                lambda: "to_char(%s, 'YYYY-MM-DD')" % self.expr(scope, r.choice(["date", "timestamp"]), depth + 1),
                lambda: "(%s)::text" % self.expr(scope, r.choice(["timestamp", "interval", "float8", "varchar"]), depth + 1),
                lambda: "repeat(%s, %d)" % (a(), r.randint(0, 2)),
            ])()
        if ty == "bool":
            return self.pred(scope, depth + 1)
        if ty == "int2":
            return r.choice([
                lambda: "(%s + %s)" % (a(), a()),
                lambda: "abs(%s)" % a(),
                lambda: "(%s)::int2" % self.expr(scope, "int4", depth + 1),
            ])()
        if ty == "varchar":
            return r.choice([
                lambda: "(%s)::varchar" % self.expr(scope, "text", depth + 1),
                lambda: "(%s)::varchar(2)" % self.expr(scope, "text", depth + 1),
                lambda: "upper(%s)::varchar" % a(),
            ])()
        if ty == "timestamp":
            return r.choice([
                lambda: "(%s + %s)" % (a(), self.expr(scope, "interval", depth + 1)),
                lambda: "(%s - %s)" % (a(), self.expr(scope, "interval", depth + 1)),
                lambda: "date_trunc('%s', %s)" % (r.choice(["day", "hour", "month", "year"]), a()),
                lambda: "(%s)::timestamp" % self.expr(scope, "date", depth + 1),
            ])()
        if ty == "interval":
            return r.choice([
                lambda: "(%s + %s)" % (a(), a()),
                lambda: "(%s * %d)" % (a(), r.randint(-2, 3)),
                lambda: "(%s - %s)" % (self.expr(scope, "timestamp", depth + 1), self.expr(scope, "timestamp", depth + 1)),
                lambda: "-%s" % a(),
                lambda: "justify_hours(%s)" % a(),
            ])()
        if ty == "date":
            return r.choice([
                lambda: "(%s + %s)" % (a(), self.expr(scope, "int4", depth + 1).replace("2147483647", "3")),
                lambda: "(%s - 1)" % a(),
                lambda: "date_trunc('month', %s)::date" % a(),
            ])()
        raise ValueError(ty)

    def pred(self, scope, depth=0, subq=True):
        r = self.rnd
        k = r.random()
        if depth > 2:
            k = r.random() * 0.45
        ty = r.choice(TYPES)
        if k < 0.3:
            op = r.choice(["=", "<>", "<", "<=", ">", ">="])
            return "%s %s %s" % (self.expr(scope, ty, depth + 1), op, self.expr(scope, ty, depth + 1))
        if k < 0.38:
            return "%s IS %sNULL" % (self.expr(scope, ty, depth + 1), r.choice(["", "NOT "]))
        if k < 0.45:
            c = self.column(scope, "bool")
            return c if c else "true"
        if k < 0.55:
            return "(%s %s %s)" % (self.pred(scope, depth + 1, subq), r.choice(["AND", "OR"]), self.pred(scope, depth + 1, subq))
        if k < 0.6:
            return "NOT (%s)" % self.pred(scope, depth + 1, subq)
        if k < 0.65:
            return "%s BETWEEN %s AND %s" % (self.expr(scope, ty, depth + 1), self.expr(scope, ty, depth + 1), self.expr(scope, ty, depth + 1))
        if k < 0.7:
            return "%s %sIN (%s)" % (self.expr(scope, ty, depth + 1), r.choice(["", "NOT "]),
                                     ", ".join(self.literal(ty) for _ in range(r.randint(1, 3))))
        if k < 0.75:
            return "%s %sLIKE '%s'" % (self.expr(scope, "text", depth + 1), r.choice(["", "NOT "]), r.choice(["a%", "%b", "_", "%", "a_c", ""]))
        if k < 0.77:
            return "(%s) IS %s%s" % (self.pred(scope, depth + 1, subq), r.choice(["", "NOT "]), r.choice(["TRUE", "FALSE", "UNKNOWN"]))
        if k < 0.8:
            return "%s IS %sDISTINCT FROM %s" % (self.expr(scope, ty, depth + 1), r.choice(["", "NOT "]), self.expr(scope, ty, depth + 1))
        if k < 0.9 and subq:
            # A correlated subquery over another table.
            t, cols = r.choice(self.schema.tables)
            alias = "s%d" % r.randint(0, 999)
            inner = [("%s.%s" % (alias, c), ty2) for c, ty2 in cols]
            if r.random() < 0.5:
                return "%sEXISTS (SELECT 1 FROM %s %s WHERE %s)" % (r.choice(["", "NOT "]), t, alias,
                                                                   self.pred(scope + inner, depth + 2, False))
            ty2 = r.choice([ty2 for _, ty2 in cols])
            return "%s %sIN (SELECT %s FROM %s %s WHERE %s)" % (self.expr(scope, ty2, depth + 1), r.choice(["", "NOT "]),
                                                               self.expr(inner, ty2, 2), t, alias, self.pred(scope + inner, depth + 2, False))
        return "%s %s ANY (ARRAY[%s])" % (self.expr(scope, "int4", depth + 1), r.choice(["=", "<", ">"]),
                                          ", ".join(self.literal("int4") for _ in range(r.randint(1, 3))))

    # ---- statements

    def setup(self):
        out = []
        for t, cols in self.schema.tables:
            out.append("CREATE TABLE %s (%s);" % (t, ", ".join("%s %s" % c for c in cols)))
            rows = []
            for i in range(self.rnd.randint(0, 12)):
                rows.append("(%s)" % ", ".join(str(i + 1) if c == "k" else self.value(ty) for c, ty in cols))
            if rows:
                out.append("INSERT INTO %s VALUES %s;" % (t, ", ".join(rows)))
        return out

    def from_clause(self):
        """A FROM of one to three tables; its scope."""
        r = self.rnd
        n = r.choice([1, 1, 2, 2, 3])
        parts = []
        scope = []
        for i in range(n):
            t, cols = r.choice(self.schema.tables)
            a = "a%d" % i
            mine = [("%s.%s" % (a, c), ty) for c, ty in cols]
            if i == 0:
                parts.append("%s %s" % (t, a))
            else:
                kind = r.choice(["JOIN", "LEFT JOIN", "RIGHT JOIN", "FULL JOIN", "CROSS JOIN", "JOIN"])
                if kind == "CROSS JOIN":
                    parts.append("CROSS JOIN %s %s" % (t, a))
                else:
                    # An equality when one is possible: the joins' fast paths.
                    common = [(c1, c2) for c1, t1 in scope for c2, t2 in mine if t1 == t2]
                    if common and r.random() < 0.7:
                        c1, c2 = r.choice(common)
                        on = "%s = %s" % (c1, c2)
                        if r.random() < 0.3:
                            on += " AND " + self.pred(scope + mine, 2, False)
                    else:
                        on = self.pred(scope + mine, 1, False)
                    parts.append("%s %s %s ON %s" % (kind, t, a, on))
            scope += mine
        return " ".join(parts), scope

    def select_items(self, scope, n=None):
        r = self.rnd
        items = []
        for _ in range(n or r.randint(1, 3)):
            ty = r.choice(TYPES)
            items.append((self.expr(scope, ty), ty))
        return items

    def query(self):
        """(sql, ordered, tlp): tlp is (base, p) for the partitioning check."""
        r = self.rnd
        k = r.random()
        frm, scope = self.from_clause()
        if k < 0.4:
            items = self.select_items(scope)
            p = self.pred(scope)
            sel = ", ".join(e for e, _ in items)
            distinct = "DISTINCT " if r.random() < 0.15 else ""
            base = "SELECT %s%s FROM %s" % (distinct, sel, frm)
            if r.random() < 0.2:
                order = ", ".join("%d" % (i + 1) for i in range(len(items)))
                return ("%s WHERE %s ORDER BY %s LIMIT %d" % (base, p, order, r.randint(1, 5)), True, None)
            return ("%s WHERE %s" % (base, p), False, None if distinct else (base, p))
        if k < 0.65:
            # Aggregates, grouped or not.
            g = self.select_items(scope, r.randint(0, 2))
            aggs = []
            for _ in range(r.randint(1, 3)):
                ty = r.choice(TYPES)
                e = self.expr(scope, ty)
                choices = ["count(*)", "count(%s)" % e, "count(DISTINCT %s)" % e, "min(%s)" % e, "max(%s)" % e]
                if ty in ("int4", "int8", "numeric"):
                    choices += ["sum(%s)" % e, "avg(%s)" % e, "sum(DISTINCT %s)" % e]
                if ty == "bool":
                    choices += ["bool_and(%s)" % e, "bool_or(%s)" % e]
                if ty == "text":
                    choices += ["string_agg(%s, ',' ORDER BY %s)" % (e, e)]
                if ty == "float8":
                    choices += ["sum(%s)" % e]
                a = r.choice(choices)
                if r.random() < 0.15:
                    a += " FILTER (WHERE %s)" % self.pred(scope, 2, False)
                aggs.append(a)
            sel = ", ".join([e for e, _ in g] + aggs)
            sql = "SELECT %s FROM %s WHERE %s" % (sel, frm, self.pred(scope))
            if g:
                sql += " GROUP BY %s" % ", ".join(str(i + 1) for i in range(len(g)))
                if r.random() < 0.3:
                    sql += " HAVING count(*) > %d" % r.randint(0, 2)
            return (sql, False, None)
        if k < 0.7:
            return self.extra_query(frm, scope)
        if k < 0.78:
            # Windows over peers: results independent of the order among ties.
            part = self.expr(scope, r.choice(TYPES))
            ty = r.choice(["int4", "int8", "numeric", "text", "date"])
            order = self.expr(scope, ty)
            items = self.select_items(scope, 1)
            fn = r.choice(["rank()", "dense_rank()", "count(*)", "sum(%s)" % self.expr(scope, "int4"),
                           "max(%s)" % self.expr(scope, "text"), "min(%s)" % order])
            ob = " ORDER BY %s" % order if r.random() < 0.7 else ""
            sql = "SELECT %s, %s OVER (PARTITION BY %s%s) FROM %s" % (items[0][0], fn, part, ob, frm)
            return (sql, False, None)
        if k < 0.9:
            # Set operations of two selects of one type.
            frm2, scope2 = self.from_clause()
            ty = r.choice(TYPES)
            a = "SELECT %s FROM %s WHERE %s" % (self.expr(scope, ty), frm, self.pred(scope))
            b = "SELECT %s FROM %s WHERE %s" % (self.expr(scope2, ty), frm2, self.pred(scope2))
            op = r.choice(["UNION", "UNION ALL", "INTERSECT", "INTERSECT ALL", "EXCEPT", "EXCEPT ALL"])
            return ("%s %s %s" % (a, op, b), False, None)
        # A scalar subquery and a derived table.
        t, cols = r.choice(self.schema.tables)
        inner = [("s.%s" % c, ty) for c, ty in cols]
        ty = r.choice([ty for _, ty in cols])
        agg = "max" if ty != "bool" else "bool_or"
        e = self.expr(scope, r.choice(TYPES))
        sql = "SELECT %s, (SELECT %s(%s) FROM %s s WHERE %s) FROM %s" % (e, agg, "s." + r.choice([c for c, t2 in cols if t2 == ty]), t,
                                                                       self.pred(scope + inner, 1, False), frm)
        if r.random() < 0.5:
            sql = "SELECT * FROM (%s) d(x, y) WHERE x IS NOT NULL OR y IS NULL" % sql
        return (sql, False, None)


    def extra_query(self, frm, scope):
        r = self.rnd
        k = r.randint(0, 5)
        if k == 0:
            # A CTE used twice.
            ty = r.choice(TYPES)
            return ("WITH w AS (SELECT %s AS x FROM %s WHERE %s) SELECT a.x, count(*) FROM w a JOIN w b ON a.x IS NOT DISTINCT FROM b.x "
                    "GROUP BY a.x" % (self.expr(scope, ty), frm, self.pred(scope)), False, None)
        if k == 1:
            # LATERAL over one table, correlated.
            t, cols = r.choice(self.schema.tables)
            inner = [("l.%s" % c, ty) for c, ty in cols]
            items = self.select_items(scope, 1)
            ty = r.choice([ty for _, ty in cols])
            return ("SELECT %s, x FROM %s, LATERAL (SELECT %s AS x FROM %s l WHERE %s ORDER BY l.k LIMIT 2) z" %
                    (items[0][0], frm, self.expr(inner, ty), t, self.pred(scope + inner, 1, False)), False, None)
        if k == 2:
            # ROLLUP, CUBE, GROUPING SETS.
            g = self.select_items(scope, 2)
            how = r.choice(["ROLLUP (1, 2)", "CUBE (1, 2)", "GROUPING SETS ((1), (2), ())"])
            # GROUPING() of a column (PostgreSQL matches its arguments by their trees:
            # a literal or a subquery twice are not one).
            cols = [c for c, _ in scope]
            gcol = r.choice(cols)
            return ("SELECT %s, %s, %s, count(*), grouping(%s) FROM %s GROUP BY %s" %
                    (gcol, g[0][0], g[1][0], gcol, frm, how.replace("(1, 2)", "(1, 2, 3)").replace("((1), (2), ())", "((1), (2), (3, 1), ())")),
                    False, None)
        if k == 3:
            # Total order: one table by its key, ORDER BY ... NULLS, OFFSET.
            t, cols = r.choice(self.schema.tables)
            sc = [("x.%s" % c, ty) for c, ty in cols]
            e = self.expr(sc, r.choice(TYPES))
            return ("SELECT x.k, %s FROM %s x WHERE %s ORDER BY %s %s NULLS %s, x.k LIMIT %d OFFSET %d" %
                    (e, t, self.pred(sc), e, r.choice(["ASC", "DESC"]), r.choice(["FIRST", "LAST"]), r.randint(1, 6), r.randint(0, 3)),
                    True, None)
        if k == 4:
            # Windows of a total order.
            t, cols = r.choice(self.schema.tables)
            sc = [("x.%s" % c, ty) for c, ty in cols]
            part = self.expr(sc, r.choice(TYPES))
            ty = r.choice(["int4", "int8", "numeric", "text", "date"])
            fn = r.choice(["row_number()", "lag(%s) " % self.expr(sc, ty), "lead(%s, 2)" % self.expr(sc, ty),
                           "first_value(%s)" % self.expr(sc, ty), "ntile(3)", "percent_rank()", "cume_dist()",
                           "sum(%s)" % self.expr(sc, "int4"), "count(%s)" % self.expr(sc, ty)])
            frame = r.choice(["", " ROWS BETWEEN 1 PRECEDING AND CURRENT ROW", " ROWS BETWEEN UNBOUNDED PRECEDING AND 1 FOLLOWING",
                              " ROWS BETWEEN CURRENT ROW AND UNBOUNDED FOLLOWING"])
            return ("SELECT x.k, %s OVER (PARTITION BY %s ORDER BY x.k%s) FROM %s x" % (fn, part, frame, t), False, None)
        # Aggregates with ORDER BY and arrays.
        t, cols = r.choice(self.schema.tables)
        sc = [("x.%s" % c, ty) for c, ty in cols]
        ty = r.choice(TYPES)
        e = self.expr(sc, ty)
        return ("SELECT %s, array_agg(%s ORDER BY x.k), string_agg((%s)::text, '|' ORDER BY x.k DESC) FROM %s x GROUP BY 1" %
                (self.expr(sc, "bool"), e, e, t), False, None)


# ---- running

def script_of(setup, queries):
    lines = ["\\set QUIET on", "\\pset format unaligned", "\\pset tuples_only on", "\\pset null NULL",
             "\\set VERBOSITY verbose", "\\set SHOW_CONTEXT never"]
    lines += setup
    for i, q in enumerate(queries):
        lines.append("\\echo @@Q %d" % i)
        lines.append(q + ";")
    lines.append("\\echo @@END")
    return "\n".join(lines) + "\n"


def parse(out):
    res = {}
    cur = None
    for line in out.splitlines():
        if line.startswith("@@Q "):
            cur = int(line[4:])
            res[cur] = []
            continue
        if line == "@@END":
            cur = None
            continue
        if cur is not None:
            res[cur].append(line)
    return res


def error_of(lines):
    for l in lines:
        if "ERROR:" in l:
            return l.split("ERROR:", 1)[1].strip()
    return None


def rows_of(lines):
    # VERBOSITY verbose's LOCATION lines are not rows.
    return [l for l in lines if not l.startswith("LOCATION:")]


DEDUP = re.compile(r"\b(DISTINCT|UNION|INTERSECT|EXCEPT|GROUP BY|min|max|OVER|greatest|least|first_value|lag|lead|array_agg)\b")
DECIMAL = re.compile(r"(-?\d+)\.(\d*?)0+\b")


def scale_free(rows):
    # Equal numerics of other scales (0.0, 0.00): which one a DISTINCT, a set
    # operation, a group or min/max keeps is either's.
    return [DECIMAL.sub(lambda m: m.group(1) + ("." + m.group(2) if m.group(2) else ""), r) for r in rows]


def same(m, p, ordered, sql=""):
    """equal, both-error, pg-refuses (PostgreSQL's 0A000), data-error (a class 22
    error on one side: where an expression is evaluated, e.g. PostgreSQL's constant
    folding at planning), different."""
    em, ep = error_of(m), error_of(p)
    if em is not None and ep is not None:
        return "both-error"
    if ep is not None and ep.startswith("0A000"):
        return "pg-refuses"
    if (em or ep or "").startswith("22"):
        return "data-error"
    if em is not None or ep is not None:
        return "different"
    m, p = rows_of(m), rows_of(p)
    if DEDUP.search(sql):
        m, p = scale_free(m), scale_free(p)
    if not ordered:
        m, p = sorted(m), sorted(p)
    return "equal" if m == p else "different"


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--msqld", default=os.path.join(pgdiff.ROOT, "build", "dev", "dsl-engine", "msqld"))
    ap.add_argument("--psql", default=shutil.which("psql"))
    ap.add_argument("--pgbin", default=None)
    ap.add_argument("--seeds", default="1:20")
    ap.add_argument("--queries", type=int, default=50)
    ap.add_argument("--report", default=None)
    ap.add_argument("--show", type=int, default=3)
    ap.add_argument("--timeout", type=int, default=600)
    ap.add_argument("--data-errors", action="store_true", help="report the data errors on one side too")
    a = ap.parse_args()
    pgbin = a.pgbin or sorted([d for d in (os.path.join("/usr/lib/postgresql", v, "bin") for v in os.listdir("/usr/lib/postgresql"))
                               if os.path.exists(os.path.join(d, "initdb"))], key=lambda d: int(d.split("/")[-2]))[-1]
    lo, hi = (int(x) for x in a.seeds.split(":"))
    tmp = tempfile.mkdtemp(prefix="sqd", dir=os.environ.get("PGDIFF_TMP", os.environ.get("TMPDIR", "/tmp")))
    pg = pgdiff.Postgres(pgbin, tmp)
    diffs = []
    total = {"queries": 0, "equal": 0, "both-error": 0, "pg-refuses": 0, "data-error": 0, "different": 0, "tlp": 0}
    try:
        for seed in range(lo, hi + 1):
            g = Gen(seed)
            setup = g.setup()
            qs = []
            kinds = []
            for _ in range(a.queries):
                sql, ordered, tlp = g.query()
                qs.append(sql)
                kinds.append(("diff", ordered, sql))
                if tlp:
                    base, p = tlp
                    qs.append(base)
                    qs.append("%s WHERE %s UNION ALL %s WHERE NOT (%s) UNION ALL %s WHERE (%s) IS NULL" % (base, p, base, p, base, p))
                    kinds.append(("tlp-base", None, None))
                    kinds.append(("tlp", None, "%s WHERE %s" % (base, p)))
            script = script_of(setup, qs)
            ms = pgdiff.Msqld(a.msqld)
            try:
                mout, mto = pgdiff.run_psql(a.psql, ms.env(), script, tmp, a.timeout)
            finally:
                ms.stop()
            pout, pto = pgdiff.run_psql(a.psql, pg.fresh(a.psql), script, tmp, a.timeout)
            if mto or pto:
                diffs.append((seed, "timeout", "\n".join(setup), "msqld %s, postgres %s" % (mto, pto), "", ""))
            mres, pres = parse(mout), parse(pout)
            for i, (kind, ordered, sql) in enumerate(kinds):
                m, p = mres.get(i, ["<not run>"]), pres.get(i, ["<not run>"])
                if kind == "tlp-base":
                    continue
                if kind == "tlp":
                    base = mres.get(i - 1, [])
                    if error_of(base) is None and error_of(m) is None and sorted(rows_of(base)) != sorted(rows_of(m)):
                        total["tlp"] += 1
                        diffs.append((seed, "tlp", "\n".join(setup), sql, "\n".join(base), "\n".join(m)))
                    continue
                total["queries"] += 1
                c = same(m, p, ordered, sql)
                total[c] += 1
                if c == "different" or (c == "data-error" and a.data_errors):
                    diffs.append((seed, c, "\n".join(setup), sql, "\n".join(m), "\n".join(p)))
    finally:
        pg.stop()
        shutil.rmtree(tmp, ignore_errors=True)
    print("seeds %s: %d queries, %d equal, %d both errors, %d PostgreSQL's 0A000, %d data errors on one side, %d different; "
          "%d partitioning failures" % (a.seeds, total["queries"], total["equal"], total["both-error"], total["pg-refuses"],
                                        total["data-error"], total["different"], total["tlp"]))
    for d in diffs[:a.show]:
        print("\n=== seed %d: %s\n%s\n--- memoria\n%s\n--- postgresql (or the partition)\n%s" % (d[0], d[1], d[3], d[4], d[5]))
    if a.report:
        with open(a.report, "w", encoding="utf-8") as f:
            for d in diffs:
                f.write("## seed %d: %s\n\n```sql\n%s\n\n%s;\n```\n\nmemoria:\n```\n%s\n```\npostgresql (tlp: the partition):\n```\n%s\n```\n\n" %
                        (d[0], d[1], d[2], d[3], d[4], d[5]))
    return 1 if total["different"] or total["tlp"] or any(d[1] == "timeout" for d in diffs) else 0


if __name__ == "__main__":
    sys.exit(main())
