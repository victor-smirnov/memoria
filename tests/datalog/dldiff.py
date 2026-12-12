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

# V7 (docs/sql-testing-plan.md, docs/sql-engine-design.md 5.2.1): random
# differential Datalog. A seed makes a program: facts of a few base relations,
# derived relations in groups (a group's rules read its own relations and lower
# groups' positively, lower groups' through negation and aggregates: stratified
# by construction), joins, constraints, arithmetic and string functors,
# aggregates, records. Soufflé and mdatalog run it and their outputs are compared
# as sets of lines, floats to 1e-12 relative: Soufflé sums floats in its rows'
# order, mdatalog exactly (independent of the order, which the incremental mode
# and parallel evaluation change). mdatalog also checks the DBSP law on it
# (--dbsp-check).
#
#   dldiff.py --mdatalog PATH [--souffle PATH] [--seeds A:B] [--keep DIR]
#
# Exit status 1 when a program differs; each is printed with both sides' text.

import argparse
import os
import random
import shutil
import subprocess
import sys
import tempfile

SYMBOLS = ["a", "b", "c", "dd", "e f", "x"]


class Rel:
    def __init__(self, name, types, group):
        self.name = name
        self.types = types      # "number", "symbol", "P" (a record [number, number])
        self.group = group


class Gen:
    def __init__(self, seed):
        self.rnd = random.Random(seed)
        self.rels = []
        self.lines = []
        self.records = self.rnd.random() < 0.3

    def pick_type(self):
        r = self.rnd.random()
        if self.records and r < 0.15:
            return "P"
        if r < 0.25:
            return self.rnd.choice(["float", "unsigned"])
        return "symbol" if r < 0.55 else "number"

    def value(self, t):
        if t == "number":
            return str(self.rnd.randint(0, 4))
        if t == "symbol":
            return '"%s"' % self.rnd.choice(SYMBOLS)
        if t == "float":
            return self.rnd.choice(["0.5", "1.25", "2.0", "-1.5", "3.0", "0.1"])
        if t == "unsigned":
            return str(self.rnd.randint(0, 5))
        return "[%d, %d]" % (self.rnd.randint(0, 3), self.rnd.randint(0, 3))

    def program(self):
        r = self.rnd
        if self.records:
            self.lines.append(".type P = [l: number, r: number]")
        for i in range(r.randint(2, 3)):
            rel = Rel("b%d" % i, [self.pick_type() for _ in range(r.randint(1, 3))], 0)
            self.rels.append(rel)
            self.decl(rel)
            for _ in range(r.randint(3, 10)):
                self.lines.append("%s(%s)." % (rel.name, ", ".join(self.value(t) for t in rel.types)))
        groups = r.randint(2, 4)
        k = 0
        for g in range(1, groups + 1):
            members = []
            for _ in range(r.randint(1, 2)):
                rel = Rel("r%d" % k, [self.pick_type() for _ in range(r.randint(1, 3))], g)
                k += 1
                if r.random() < 0.15:
                    t = r.choice(["number", "symbol"])
                    rel.types = [t, t]
                    rel.eqrel = True
                self.rels.append(rel)
                members.append(rel)
                self.decl(rel, output=True)
            for rel in members:
                made = 0
                for _ in range(r.randint(1, 3) * 6):
                    if made >= 3:
                        break
                    rule = self.rule(rel)
                    if rule:
                        self.lines.append(rule)
                        made += 1
        return "\n".join(self.lines) + "\n"

    def decl(self, rel, output=False):
        attrs = ", ".join("a%d: %s" % (i, t) for i, t in enumerate(rel.types))
        self.lines.append(".decl %s(%s)%s" % (rel.name, attrs, " eqrel" if getattr(rel, "eqrel", False) else ""))
        if output:
            self.lines.append(".output %s" % rel.name)

    # ---- rules

    def rule(self, head):
        r = self.rnd
        lower = [x for x in self.rels if x.group < head.group]
        same = [x for x in self.rels if x.group <= head.group]
        recursive = False
        self.n = 0
        bound = {}              # variable: its type
        body = []
        for i in range(r.randint(1, 3)):
            # The first from below: a rule that reads only its own group's has nothing to start from.
            rel = r.choice(lower if i == 0 else same)
            if rel.group == head.group:
                recursive = True
            args = []
            for t in rel.types:
                same_t = [v for v, vt in bound.items() if vt == t]
                if same_t and r.random() < 0.5:
                    args.append(r.choice(same_t))
                elif r.random() < 0.1:
                    args.append(self.value(t))
                elif r.random() < 0.1:
                    args.append("_")
                elif t == "P" and r.random() < 0.5:
                    x, y = self.var(), self.var()
                    bound[x] = bound[y] = "number"
                    args.append("[%s, %s]" % (x, y))
                else:
                    v = self.var()
                    bound[v] = t
                    args.append(v)
            body.append("%s(%s)" % (rel.name, ", ".join(args)))
        # constraints
        for _ in range(r.randint(0, 2)):
            c = self.constraint(bound, recursive)
            if c:
                body.append(c)
        # negation of a lower group's relation
        if lower and r.random() < 0.35:
            rel = r.choice(lower)
            args = []
            for t in rel.types:
                same_t = [v for v, vt in bound.items() if vt == t]
                args.append(r.choice(same_t) if same_t and r.random() < 0.8 else "_")
            if any(a != "_" for a in args):
                body.append("!%s(%s)" % (rel.name, ", ".join(args)))
        # an aggregate over a lower group's relation
        if lower and r.random() < 0.3:
            agg = self.aggregate(lower, bound)
            if agg:
                body.append(agg)
        # the head
        args = []
        for t in head.types:
            same_t = [v for v, vt in bound.items() if vt == t]
            if not same_t:
                if recursive or r.random() < 0.5:
                    return None
                args.append(self.value(t))
                continue
            v = r.choice(same_t)
            if not recursive and r.random() < 0.3:
                args.append(self.expr(v, t, bound))
            else:
                args.append(v)
        return "%s(%s) :- %s." % (head.name, ", ".join(args), ", ".join(body))

    def var(self):
        self.n += 1
        return "v%d" % self.n

    def constraint(self, bound, recursive):
        r = self.rnd
        nums = [v for v, t in bound.items() if t == "number"]
        syms = [v for v, t in bound.items() if t == "symbol"]
        others = [(v, t) for v, t in bound.items() if t in ("float", "unsigned")]
        if others and r.random() < 0.3:
            x, t = r.choice(others)
            same = [v for v, vt in bound.items() if vt == t and v != x]
            y = r.choice(same) if same and r.random() < 0.5 else self.value(t)
            if t == "unsigned" and r.random() < 0.4:
                x = "(%s band %d)" % (x, r.randint(1, 3))
            return "%s %s %s" % (x, r.choice(["<", "<=", ">", "!=", "="]), y)
        if nums and (not syms or r.random() < 0.6):
            x = r.choice(nums)
            op = r.choice(["<", "<=", ">", ">=", "!=", "="])
            others = [v for v in nums if v != x]
            y = r.choice(others) if others and r.random() < 0.5 else str(r.randint(0, 4))
            if r.random() < 0.3:
                y = "%s %s %d" % (y, r.choice(["+", "-", "*"]), r.randint(1, 3))
            return "%s %s %s" % (x, op, y)
        if syms:
            x = r.choice(syms)
            c = r.random()
            if c < 0.15:
                return 'contains("%s", %s)' % (r.choice(["a", "d", " "]), x)
            if c < 0.3:
                return 'match("%s", %s)' % (r.choice(["[a-c]", "d+", ".* .*", "x?"]), x)
            if c < 0.5:
                return "strlen(%s) %s %d" % (x, r.choice(["<", ">", "="]), r.randint(1, 3))
            if c < 0.7 and not recursive:
                # a new variable bound by an equality (not in a recursion: it would not end)
                v = self.var()
                bound[v] = "symbol"
                return '%s = cat(%s, "%s")' % (v, x, r.choice(SYMBOLS))
            return '%s %s %s' % (x, r.choice(["<", "!=", "="]), r.choice(syms + ['"%s"' % r.choice(SYMBOLS)]))
        return None

    def expr(self, v, t, bound):
        r = self.rnd
        if t == "number":
            nums = [x for x, xt in bound.items() if xt == "number"]
            return r.choice(["%s + %d" % (v, r.randint(1, 3)), "%s * %d" % (v, r.randint(2, 3)),
                             "%s %% %d" % (v, r.randint(2, 4)), "%s - %s" % (v, r.choice(nums)),
                             "max(%s, %s)" % (v, r.choice(nums)), "min(%s, 3)" % v,
                             "(%s bxor %d)" % (v, r.randint(1, 7)), "%s ^ 2" % v, "-%s" % v,
                             "%s / %d" % (v, r.randint(1, 3))])
        if t == "float":
            return r.choice(["%s + 0.5" % v, "%s * 2.0" % v, "%s / 4.0" % v, "-%s" % v])
        if t == "unsigned":
            return r.choice(["%s + 1" % v, "(%s bor 8)" % v, "%s * 3" % v])
        if t == "symbol":
            syms = [x for x, xt in bound.items() if xt == "symbol"]
            nums = [x for x, xt in bound.items() if xt == "number"]
            opts = ["cat(%s, %s)" % (v, r.choice(syms)), 'cat("<", %s)' % v, "substr(%s, 1, 2)" % v]
            if nums:
                opts.append("to_string(%s)" % r.choice(nums))
            return r.choice(opts)
        return v

    def aggregate(self, lower, bound):
        r = self.rnd
        rel = r.choice(lower)
        fn = r.choice(["count", "sum", "min", "max", "mean"])
        # mean's target is a float (Soufflé's), the others' a number here
        nums = [i for i, t in enumerate(rel.types) if t == ("float" if fn == "mean" else "number")]
        args = []
        outer = False
        local = None
        for i, t in enumerate(rel.types):
            same_t = [v for v, vt in bound.items() if vt == t]
            if same_t and r.random() < 0.4:
                args.append(r.choice(same_t))
                outer = True
            elif i in nums and local is None:
                local = "w%d" % i
                args.append(local)
            else:
                args.append("_")
        if fn != "count" and local is None:
            fn = "count"
        v = self.var()
        bound[v] = "float" if fn == "mean" else "number"
        target = "" if fn == "count" else " " + local
        if fn in ("min", "max") and not outer:
            # an empty body: min and max give no value (no tuple), as in Soufflé
            pass
        return "%s = %s%s : { %s(%s) }" % (v, fn, target, rel.name, ", ".join(args))


def run(cmd, cwd=None, timeout=120):
    try:
        p = subprocess.run(cmd, cwd=cwd, capture_output=True, text=True, timeout=timeout)
    except subprocess.TimeoutExpired:
        return -1, "timed out after %d s" % timeout
    return p.returncode, p.stdout + p.stderr


def same_line(a, b):
    fa, fb = a.split("\t"), b.split("\t")
    if len(fa) != len(fb):
        return False
    for x, y in zip(fa, fb):
        if x == y:
            continue
        try:
            u, v = float(x), float(y)
        except ValueError:
            return False
        if abs(u - v) > 1e-12 * max(abs(u), abs(v)):
            return False
    return True


def compare(want_dir, got_dir):
    problems = []
    for name in sorted(os.listdir(want_dir)):
        if not name.endswith(".csv"):
            continue
        with open(os.path.join(want_dir, name)) as f:
            want = sorted(f.read().splitlines())
        path = os.path.join(got_dir, name)
        if not os.path.exists(path):
            problems.append("%s: not written" % name)
            continue
        with open(path) as f:
            got = sorted(f.read().splitlines())
        if want == got:
            continue
        if len(want) == len(got) and all(same_line(a, b) for a, b in zip(want, got)):
            continue
        miss = [x for x in want if x not in got][:5]
        extra = [x for x in got if x not in want][:5]
        problems.append("%s: %d lines, Soufflé %d\n%s" % (name, len(got), len(want),
                        "\n".join(["  - " + x for x in miss] + ["  + " + x for x in extra])))
    return problems


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--mdatalog", required=True)
    ap.add_argument("--souffle", default=shutil.which("souffle") or "souffle")
    ap.add_argument("--seeds", default="1:50")
    ap.add_argument("--keep", help="a directory to keep the programs that differ in")
    args = ap.parse_args()
    a, b = (int(x) for x in args.seeds.split(":"))
    bad = skipped = 0
    tmp = tempfile.mkdtemp(prefix="dldiff-")
    try:
        for seed in range(a, b):
            text = Gen(seed).program()
            d = os.path.join(tmp, str(seed))
            os.makedirs(d)
            prog = os.path.join(d, "p.dl")
            with open(prog, "w") as f:
                f.write(text)
            rc, out = run([args.souffle, prog, "-D", d])
            if rc != 0 or "Error" in out:
                # The generator's program is not Soufflé's: not a difference of ours.
                skipped += 1
                print("seed %d: skipped, Soufflé refuses it:\n%s" % (seed, out.strip()))
                continue
            problems = []
            got = os.path.join(d, "got")
            os.makedirs(got)
            rc, out = run([args.mdatalog, prog, "-D", got])
            if rc != 0:
                problems.append("mdatalog:\n" + out)
            else:
                problems += compare(d, got)
            rc, out = run([args.mdatalog, prog, "--dbsp-check", str(seed)])
            if rc != 0:
                problems.append("--dbsp-check:\n" + out)
            if problems:
                bad += 1
                print("seed %d differs:\n%s\n%s" % (seed, text, "\n".join(problems)))
                if args.keep:
                    shutil.copytree(d, os.path.join(args.keep, str(seed)), dirs_exist_ok=True)
    finally:
        shutil.rmtree(tmp, ignore_errors=True)
    print("dldiff: %d programs, %d differ, %d skipped" % (b - a, bad, skipped))
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
