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

# memoria_sql's test (docs/sql-capi-design.md, F2): one DB-API program,
# embedded or through psycopg by its connection string; tests/bindings/run.py
# compares the outputs.
#
#   python_test.py PACKAGE MODE      MODE: memory, file:PATH, remote

import datetime as dt
import decimal
import os
import sys

sys.path.insert(0, sys.argv[1])
import memoria_sql as ms  # noqa: E402

mode = sys.argv[2]
if mode == "memory":
    target = ":memory:"
elif mode.startswith("file:"):
    target = mode[5:]
else:
    target = "postgresql://%s@%s:%s/%s" % (os.environ["PGUSER"], os.environ["PGHOST"], os.environ["PGPORT"], os.environ["PGDATABASE"])


def show(v):
    # Aware datetimes in UTC: the connection's zone is the driver's.
    if isinstance(v, dt.datetime) and v.tzinfo is not None:
        return "aware " + v.astimezone(dt.timezone.utc).isoformat()
    if isinstance(v, (tuple, list)):
        return "(" + ", ".join(show(x) for x in v) + ")"
    return repr(v)


def log(*xs):
    print(" | ".join(show(x) for x in xs))


def status(conn):
    s = getattr(conn, "transaction_status", None)
    if isinstance(s, str):
        return s
    return {"IDLE": "I", "INTRANS": "T", "INERROR": "E"}[conn.info.transaction_status.name]


def classes(e):
    return [c.__name__ for c in type(e).__mro__ if c.__name__ in ("IntegrityError", "ProgrammingError", "DataError")]


conn = ms.connect(target)
log("connected", status(conn))
conn.add_notice_handler(lambda d: log("notice", d.severity, d.sqlstate, d.message_primary))
cur = conn.cursor()
cur.execute("DROP TABLE IF EXISTS t")
cur.execute("CREATE TABLE t(id int PRIMARY KEY, name text, price numeric(10,2), ok boolean, born date, at timestamp, f float8, "
            "big bigint, data bytea)")
log("create", cur.rowcount, cur.statusmessage, cur.description, status(conn))
rows = [(1, "one", decimal.Decimal("1.50"), True, dt.date(2026, 1, 2), dt.datetime(2026, 1, 2, 3, 4, 5, 250000), 0.5, 2 ** 40,
         b"\x00\x01\xff"),
        (2, "two's", None, False, None, None, -1.25, -7, None),
        (3, "три", decimal.Decimal("-0.01"), None, dt.date(1999, 12, 31), dt.datetime(1999, 12, 31, 23, 59, 59), 1e300, 0, b"")]
cur.executemany("INSERT INTO t VALUES (%s, %s, %s, %s, %s, %s, %s, %s, %s)", rows)
log("executemany", cur.rowcount, status(conn))
conn.commit()
log("committed", status(conn))

cur.execute("SELECT * FROM t ORDER BY id")
log("description", [(d.name, d.type_code) for d in cur.description], cur.rowcount, cur.statusmessage)
log("fetchone", cur.fetchone())
log("fetchmany", cur.fetchmany(1))
log("fetchall", cur.fetchall())
log("after the end", cur.fetchone(), cur.fetchall())
log("same rows", list(cur.execute("SELECT * FROM t ORDER BY id")) == [tuple(r) for r in rows])

cur.execute("SELECT name FROM t WHERE id = %(id)s AND name <> %(n)s AND id < %(id)s + 1", {"id": 1, "n": "x"})
log("named", cur.fetchall())
cur.execute("SELECT '100%%' AS pct, %s::text AS s, '%%s' AS lit, %s AS n, %s AS big, %s AS f, %s AS t -- 50%%\n",
            ("a'b", 7, 2 ** 40, 0.5, True))
log("escapes", cur.fetchall())
cur.execute("SELECT '50%' AS raw, 'it''s' AS q")
log("no parameters", cur.fetchall())
# Memoria SQL's arrays have one dimension (docs/sql-pg-compat-design.md, P-a).
cur.execute("SELECT ARRAY[1, 2, NULL], ARRAY['a b', 'c\"d', NULL], %s::int[], %s::text[]", ([3, 4], ["x", None, "y z"]))
log("arrays", cur.fetchall())
cur.execute("SELECT %s = ANY(%s::int[]), %s::text IS NULL", (2, [1, 2], None))
log("any", cur.fetchall())
cur.execute("SELECT interval '1 day 02:00:00', timestamptz '2026-12-05 10:00:00+00', time '10:11:12.5', 1::int2, 2::int4, "
            "3.5::float4, 'x'::varchar(3), 'y'::char(2), true, 10::numeric / 4")
log("types", [d.type_code for d in cur.description], cur.fetchall())
cur.execute("SELECT %s::date + 1, %s::timestamp, %s::numeric * 2, %s::bytea", (dt.date(2026, 2, 28), dt.datetime(2026, 3, 1, 12),
                                                                              decimal.Decimal("2.25"), b"\x10"))
log("parameters typed", cur.fetchall())
cur.execute("SELECT %s, %s, %s", (2 ** 62, -(2 ** 62), 12345678901234567890123))
log("big integers", cur.fetchall())

# Errors: the class and SQLSTATE; the transaction fails until rollback.
try:
    cur.execute("INSERT INTO t(id, name) VALUES (1, 'dup')")
    log("no error")
except ms.Error if not mode == "remote" else Exception as e:
    log("unique", e.sqlstate, classes(e), status(conn), e.diag.message_detail)
try:
    cur.execute("SELECT 1")
except Exception as e:
    log("in a failed transaction", e.sqlstate, status(conn))
conn.rollback()
log("rolled back", status(conn))
for q in ("SELECT nope FROM t", "SELECT 1 / 0", "SELECT * FROM missing"):
    try:
        cur.execute(q)
    except Exception as e:
        log("error", q, e.sqlstate, classes(e))
    conn.rollback()
try:
    cur.execute("SELECT %s, %s", (1,))
except Exception as e:
    log("parameters miscounted", type(e).__name__ in ("ProgrammingError",))

# Transactions: transaction() blocks, savepoints inside; autocommit.
with conn.transaction():
    cur.execute("INSERT INTO t(id, name) VALUES (10, 'ten')")
    try:
        with conn.transaction():
            cur.execute("INSERT INTO t(id, name) VALUES (11, 'eleven')")
            raise RuntimeError("inner")
    except RuntimeError:
        pass
conn.commit()
cur.execute("SELECT id FROM t WHERE id >= 10 ORDER BY id")
log("savepoint rolled back", cur.fetchall())
conn.rollback()
conn.autocommit = True
cur.execute("INSERT INTO t(id, name) VALUES (12, 'twelve')")
log("autocommit", status(conn))
cur.execute("DROP TABLE IF EXISTS nope")
cur.execute("SELECT 1 AS a; SELECT 2 AS b, 3 AS c")
log("first set", cur.description[0].name, cur.fetchall())
log("nextset", cur.nextset(), [d.name for d in cur.description], cur.fetchall(), cur.nextset())
cur.execute("SELECT i, 'v' || i FROM generate_series(1, 1000) i")
log("a thousand rows", cur.rowcount, sum(r[0] for r in cur))
cur.execute("UPDATE t SET name = upper(name) WHERE id < 3")
log("update", cur.rowcount, cur.statusmessage)
cur.execute("DELETE FROM t WHERE id = 12 RETURNING id, name")
log("returning", cur.rowcount, cur.fetchall())
with conn.cursor() as c2:
    c2.execute("SELECT count(*) FROM t")
    log("another cursor", c2.fetchone())
# Review Q-R10: a script with parameters is refused before it runs.
try:
    cur.execute("INSERT INTO t(id, name) VALUES (%s, 'm'); SELECT 1", (13,))
except Exception as e:
    log("a script with parameters", e.sqlstate)
cur.execute("SELECT count(*) FROM t WHERE id = 13")
log("nothing of it ran", cur.fetchone())
# F58 C4: COPY by psycopg's cursor.copy().
cur.execute("CREATE TABLE cp(a int, b text, c date)")
with cur.copy("COPY cp FROM STDIN") as cp:
    cp.write("1\tone\t2026-01-02\n")
    cp.write(b"2\t\\N\t\\N\n")
    cp.write_row((3, "tab\there\nline \\ x", dt.date(1999, 12, 31)))
    cp.write_row((4, None, None))
log("copy from", cur.rowcount, cur.statusmessage)
with cur.copy("COPY cp (a, b) FROM STDIN (FORMAT csv)") as cp:
    cp.write("5,\"quoted, \"\"x\"\"\"\n6,\n")
log("copy from csv", cur.rowcount)
with cur.copy("COPY (SELECT * FROM cp ORDER BY a) TO STDOUT") as cp:
    log("copy to", b"".join(bytes(b) for b in cp))
with cur.copy("COPY (SELECT a, b FROM cp WHERE a > %s ORDER BY a) TO STDOUT", (2,)) as cp:
    log("copy rows", list(cp.rows()))
log("copy to rowcount", cur.rowcount)
with cur.copy("COPY cp TO STDOUT (FORMAT binary)") as cp:
    data = b"".join(bytes(b) for b in cp)
log("copy binary", data[:11], len(data))
cur.execute("CREATE TABLE cp2 (LIKE cp)")
with cur.copy("COPY cp2 FROM STDIN (FORMAT binary)") as cp:
    cp.write(data)
cur.execute("SELECT count(*) FROM (SELECT * FROM cp EXCEPT SELECT * FROM cp2) x")
log("copy binary back", cur.rowcount, cur.fetchone())
try:
    with cur.copy("COPY cp FROM STDIN") as cp:
        cp.write("7\tseven\t\\N\n")
        raise KeyError("stop")
except KeyError as e:
    log("copy failed in the block", repr(e))
cur.execute("SELECT count(*) FROM cp")
log("nothing of it", cur.fetchone())
try:
    with cur.copy("COPY cp FROM STDIN") as cp:
        cp.write("x\ty\t\\N\n")
except Exception as e:
    log("copy error", e.sqlstate, str(e).splitlines()[0])
cur.execute("DROP TABLE cp, cp2")
if mode == "memory":
    # The package's own: copy_expert (psycopg2's) streams a file object.
    import io
    cur.execute("CREATE TABLE cx(a int, b text)")
    cur.copy_expert("COPY cx FROM STDIN", io.StringIO("".join("%d\tv%d\n" % (i, i) for i in range(5000))), size=1000)
    print("# copy_expert from", cur.rowcount)
    out = io.StringIO()
    cur.copy_expert("COPY (SELECT * FROM cx WHERE a < 3 ORDER BY a) TO STDOUT (FORMAT csv)", out)
    print("# copy_expert to", repr(out.getvalue()))
    out = io.BytesIO()
    cur.copy_expert("COPY cx TO STDOUT", out)
    print("# copy_expert bytes", len(out.getvalue()), cur.rowcount)
    cur.copy_expert("COPY cx FROM STDIN", ["9", "000\tsplit\n", b"", b"9001\tb\n"])
    print("# copy_expert chunks", cur.rowcount)
    def bad():
        raise ValueError("source broke")
    try:
        cur.copy_expert("COPY cx FROM STDIN", type("F", (), {"read": lambda self, n: bad()})())
    except ms.Error as e:
        print("# copy_expert source error", e.sqlstate, str(e), repr(e.__cause__))
    # Q-R21: the connection's statements inside the source's read are refused
    # (a DROP TABLE of the COPY's table crashed the process); after it they run.
    cur2 = conn.cursor()
    class Reenter:
        n, err = 0, None
        def read(self, size):
            self.n += 1
            if self.n > 1:
                return ""
            try:
                cur2.execute("DROP TABLE cx")
            except ms.Error as e:
                self.err = (e.sqlstate, str(e).splitlines()[0])
            return "7\tq\n"
    r = Reenter()
    cur.copy_expert("COPY cx FROM STDIN", r)
    assert r.err == ("55000", "another command is already in progress"), r.err
    assert cur.execute("SELECT count(*) FROM cx WHERE b = 'q'").fetchone() == (1,)
    print("# copy_expert re-entered", r.err)
    # Review Q-R29: close() inside the source is refused (55000) and the
    # connection stays open (it was marked closed, its handle lost, 58030).
    class CloseIn:
        n, err = 0, None
        def read(self, size):
            self.n += 1
            if self.n > 1:
                return ""
            try:
                conn.close()
            except ms.Error as e:
                self.err = (e.sqlstate, conn.closed)
            return "8\tc\n"
    r = CloseIn()
    cur.copy_expert("COPY cx FROM STDIN", r)
    assert r.err == ("55000", False), r.err
    assert cur.execute("SELECT count(*) FROM cx WHERE b = 'c'").fetchone() == (1,)
    # The native layer: the running statement's streams or finalize from its
    # own callback are refused, its state kept (a crash: freed under the call).
    st, _ = conn._db.prepare(b"COPY cx FROM STDIN", 0, ())
    seen = []
    def native_reader():
        if seen:
            return None
        for f in (lambda: st.copy_streams(lambda: None, None), st.close):
            try:
                f()
            except ms.Error as e:
                seen.append(e.sqlstate)
        return b"9\tn\n"
    st.copy_streams(native_reader, None)
    st.run()
    assert seen == ["55000", "55000"] and st.tag() == "COPY 1", (seen, st.tag())
    st.close()
    # A source's chunk is str or bytes: an int was bytes(n), n zero bytes.
    try:
        cur.copy_expert("COPY cx FROM STDIN", [12])
    except ms.Error as e:
        assert (e.sqlstate, str(e.__cause__)) == ("57014", "a COPY source gives str or bytes, not int"), e
        print("# copy_expert int chunk", e.sqlstate, repr(e.__cause__))
    conn.rollback()
    # A sink's KeyboardInterrupt is raised as itself (it was an OperationalError).
    class Interrupt:
        def write(self, b):
            raise KeyboardInterrupt("stop")
    try:
        cur.copy_expert("COPY cx TO STDOUT", Interrupt())
    except KeyboardInterrupt as e:
        print("# copy_expert interrupted", repr(e))
    conn.rollback()
    # A notice handler's exception is logged, the statement's result kept.
    import logging
    logging.getLogger("memoria_sql").disabled = True
    def broken(d):
        raise RuntimeError("handler broke")
    with ms.connect() as nc:
        nc.add_notice_handler(broken)
        ncur = nc.execute("DROP TABLE IF EXISTS nosuch")
        print("# notice handler raised, statement kept", ncur.statusmessage)
    # One connection, threads: its calls one at a time (they ran the engine at
    # once, a crash).
    import threading
    with ms.connect(autocommit=True) as tc:
        tc.execute("CREATE TABLE th(a int)")
        def work():
            for i in range(100):
                tc.execute("INSERT INTO th VALUES (%s)", (i,))
        ts = [threading.Thread(target=work) for _ in range(4)]
        [t.start() for t in ts]
        [t.join() for t in ts]
        print("# threads", tc.execute("SELECT count(*) FROM th").fetchone())
    cur.execute("DROP TABLE cx")
conn.close()
log("closed", conn.closed)

if mode.startswith("file:"):
    # Written at close: read again.
    with ms.connect(target) as again:
        print("# reopened", again.execute("SELECT count(*), max(name) FROM t").fetchone())
