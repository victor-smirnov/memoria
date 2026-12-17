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

# psycopg 3 (over libpq) against a server: msqld or PostgreSQL, the same
# expectations (tests/drivers/run.py). Connection from the PG* variables.

import datetime as dt
import decimal
import os
import sys

import psycopg
from psycopg import errors

SERVER = os.environ["SERVER"]
failures = []


def check(what, got, expected):
    if got != expected:
        failures.append(what)
        print("FAILED %s: got %r, expected %r" % (what, got, expected))


def sqlstate_of(conn, sql, params=None):
    try:
        conn.execute(sql, params)
    except psycopg.Error as e:
        return e.sqlstate
    return None


UTC = dt.timezone.utc
ROW = (1, True, 7, 70000, 7000000000, 1.5, 2.25, decimal.Decimal("12345.67"), "text ünïcödé 日本", "varchar", "ab ",
       b"\x00\x01\xff", dt.date(2026, 12, 5), dt.time(10, 11, 12, 345678), dt.datetime(2026, 12, 5, 10, 11, 12, 500000),
       dt.datetime(2026, 12, 5, 10, 11, 12, tzinfo=UTC), dt.timedelta(days=3, hours=4, minutes=5))
COLUMNS = ("id int PRIMARY KEY, b boolean, i2 smallint, i4 integer, i8 bigint, f4 real, f8 double precision, "
           "n numeric(10,2), t text, v varchar(20), c char(3), y bytea, d date, tm time, ts timestamp, tz timestamptz, iv interval")


def main():
    conn = psycopg.connect(autocommit=True)
    check("server_encoding", conn.info.parameter_status("server_encoding"), "UTF8")
    check("integer_datetimes", conn.info.parameter_status("integer_datetimes"), "on")
    check("transaction status idle", conn.info.transaction_status, psycopg.pq.TransactionStatus.IDLE)

    conn.execute("DROP TABLE IF EXISTS all_types")
    conn.execute("CREATE TABLE all_types(%s)" % COLUMNS)
    conn.execute("INSERT INTO all_types VALUES (%s)" % ", ".join(["%s"] * len(ROW)), ROW)
    # The same row with binary parameters, read back in text and in binary.
    row2 = (2,) + ROW[1:]
    conn.execute("INSERT INTO all_types VALUES (%s)" % ", ".join(["%b"] * len(ROW)), row2)
    for binary in (False, True):
        cur = conn.cursor(binary=binary)
        cur.execute("SELECT * FROM all_types ORDER BY id")
        rows = cur.fetchall()
        check("columns (binary=%s)" % binary, [d.name for d in cur.description],
              ["id", "b", "i2", "i4", "i8", "f4", "f8", "n", "t", "v", "c", "y", "d", "tm", "ts", "tz", "iv"])
        check("row of every type, text parameters (binary=%s)" % binary, rows[0], ROW)
        check("row of every type, binary parameters (binary=%s)" % binary, rows[1], row2)
    check("type oids", [d.type_code for d in cur.description],
          [23, 16, 21, 23, 20, 700, 701, 1700, 25, 1043, 1042, 17, 1082, 1083, 1114, 1184, 1186])

    # NULLs of every type.
    conn.execute("INSERT INTO all_types(id) VALUES (3)")
    check("nulls", conn.execute("SELECT * FROM all_types WHERE id = 3").fetchone(), (3,) + (None,) * (len(ROW) - 1))

    # Parameters in expressions, the server's inference of their types.
    check("parameter arithmetic", conn.execute("SELECT %s::int + 1, %s || 'b', %s::numeric * 2", (41, "a", decimal.Decimal("1.25"))).fetchone(),
          (42, "ab", decimal.Decimal("2.50")))
    check("empty result", conn.execute("SELECT id FROM all_types WHERE id < 0").fetchall(), [])
    check("rowcount", conn.execute("UPDATE all_types SET t = 'x' WHERE id >= 2").rowcount, 2)
    check("returning", conn.execute("DELETE FROM all_types WHERE id = 3 RETURNING id, t").fetchall(), [(3, "x")])

    # Prepared statements (prepare_threshold): the server's named statements reused.
    conn.prepare_threshold = 0
    for i in range(10, 15):
        conn.execute("INSERT INTO all_types(id, t) VALUES (%s, %s)", (i, "p%d" % i))
    check("prepared inserts", conn.execute("SELECT count(*) FROM all_types WHERE id BETWEEN 10 AND 14").fetchone(), (5,))
    conn.execute("CREATE TABLE after_ddl(x int)")   # psycopg's DEALLOCATE ALL after DDL
    conn.execute("INSERT INTO all_types(id, t) VALUES (%s, %s)", (15, "p15"))
    conn.prepare_threshold = 5

    # executemany, a large result.
    cur = conn.cursor()
    cur.executemany("INSERT INTO all_types(id, i4) VALUES (%s, %s)", [(i, i * 2) for i in range(100, 1100)])
    cur.execute("SELECT id, i4 FROM all_types WHERE id >= 100 ORDER BY id")
    rows = cur.fetchall()
    check("executemany and 1000 rows", (len(rows), rows[0], rows[-1]), (1000, (100, 200), (1099, 2198)))
    cur.execute("SELECT g FROM generate_series(1, 20000) g")
    check("a 20000-row result", sum(r[0] for r in cur), 20000 * 20001 // 2)

    # Transactions.
    conn.autocommit = False
    conn.execute("INSERT INTO all_types(id) VALUES (20)")
    check("in transaction", conn.info.transaction_status, psycopg.pq.TransactionStatus.INTRANS)
    conn.rollback()
    check("rollback", conn.execute("SELECT count(*) FROM all_types WHERE id = 20").fetchone(), (0,))
    conn.commit()
    with conn.transaction():
        conn.execute("INSERT INTO all_types(id) VALUES (21)")
        try:
            with conn.transaction():   # a savepoint
                conn.execute("INSERT INTO all_types(id) VALUES (22)")
                raise RuntimeError("roll back to the savepoint")
        except RuntimeError:
            pass
    check("savepoint", conn.execute("SELECT id FROM all_types WHERE id IN (21, 22)").fetchall(), [(21,)])
    conn.commit()
    conn.autocommit = True

    # Errors: SQLSTATEs, the connection usable after.
    check("undefined table", sqlstate_of(conn, "SELECT * FROM nope"), "42P01")
    check("undefined column", sqlstate_of(conn, "SELECT nope FROM all_types"), "42703")
    check("unique violation", sqlstate_of(conn, "INSERT INTO all_types(id) VALUES (1)"), "23505")
    check("not null violation", sqlstate_of(conn, "INSERT INTO all_types(id) VALUES (NULL)"), "23502")
    check("invalid text representation", sqlstate_of(conn, "SELECT %s::int", ("x",)), "22P02")
    check("division by zero", sqlstate_of(conn, "SELECT 1 / 0"), "22012")
    check("syntax error", sqlstate_of(conn, "SELEC 1"), "42601")
    try:
        conn.execute("SELECT * FROM nope")
    except errors.UndefinedTable as e:
        check("error class and message", (type(e).__name__, e.diag.message_primary, e.diag.severity),
              ("UndefinedTable", 'relation "nope" does not exist', "ERROR"))
    # G5 (F14): the error's object, psycopg's diag.
    conn.execute("CREATE TEMP TABLE diag_t (k int PRIMARY KEY, v int NOT NULL)")
    try:
        conn.execute("INSERT INTO diag_t VALUES (1, NULL)")
    except errors.NotNullViolation as e:
        check("error object fields", (e.diag.table_name, e.diag.column_name, e.diag.constraint_name),
              ("diag_t", "v", None))
    conn.execute("INSERT INTO diag_t VALUES (1, 1)")
    try:
        conn.execute("INSERT INTO diag_t VALUES (1, 1)")
    except errors.UniqueViolation as e:
        check("error constraint field", (e.diag.table_name, e.diag.constraint_name), ("diag_t", "diag_t_pkey"))
    conn.execute("DROP TABLE diag_t")
    check("usable after errors", conn.execute("SELECT 1").fetchone(), (1,))
    conn.autocommit = False
    check("error in a transaction", sqlstate_of(conn, "SELECT 1 / 0"), "22012")
    check("aborted transaction", sqlstate_of(conn, "SELECT 1"), "25P02")
    conn.rollback()
    conn.autocommit = True

    # Several statements in one Query; pipeline mode.
    cur = conn.cursor()
    cur.execute("SELECT 1 AS a; SELECT 'two' AS b")
    results = [cur.fetchall()]
    while cur.nextset():
        results.append(cur.fetchall())
    check("several statements", results, [[(1,)], [("two",)]])
    with conn.pipeline():
        c1 = conn.execute("INSERT INTO all_types(id) VALUES (%s) RETURNING id", (30,))
        c2 = conn.execute("SELECT count(*) FROM all_types WHERE id = %s", (30,))
    check("pipeline", (c1.fetchone(), c2.fetchone()), ((30,), (1,)))

    # Arrays (docs/sql-pg-compat-design.md, P1): lists bound as arrays.
    check("= ANY(list)", conn.execute("SELECT id FROM all_types WHERE id = ANY(%s) ORDER BY id", ([1, 2, 99],)).fetchall(), [(1,), (2,)])
    check("arrays read", conn.execute("SELECT ARRAY[1, NULL, 3], ARRAY['a b', 'c'], %s::text[]", (["x", None, "y"],)).fetchone(),
          ([1, None, 3], ["a b", "c"], ["x", None, "y"]))
    check("array_agg and unnest", conn.execute("SELECT array_agg(x ORDER BY x) FROM unnest(%s::int[]) x", ([3, 1, 2],)).fetchone(),
          ([1, 2, 3],))
    with conn.cursor(binary=True) as bc:
        bc.execute("SELECT %b::int8[], ARRAY[1.5, 2.25]::numeric[], ARRAY[DATE '2026-12-05']", ([7, None, 9],))
        check("arrays in binary", bc.fetchone(), ([7, None, 9], [decimal.Decimal("1.5"), decimal.Decimal("2.25")], [dt.date(2026, 12, 5)]))

    # Server-side (named) cursors: DECLARE, FETCH, MOVE, CLOSE
    # (docs/sql-session-messages-design.md, S3).
    with conn.transaction():
        with conn.cursor(name="big") as nc:
            nc.itersize = 3
            nc.execute("SELECT i, 'v' || i FROM generate_series(1, 10) i WHERE i > %s ORDER BY i", (2,))
            check("named cursor's description", [d.name for d in nc.description], ["i", "?column?"])
            check("named cursor fetchone", nc.fetchone(), (3, "v3"))
            check("named cursor fetchmany", nc.fetchmany(2), [(4, "v4"), (5, "v5")])
            check("named cursor iterated", [r[0] for r in nc], [6, 7, 8, 9, 10])
        with conn.cursor(name="sc", scrollable=True) as sc:
            sc.execute("SELECT i FROM generate_series(1, 5) i ORDER BY i")
            sc.scroll(3, mode="absolute")
            check("scroll absolute", sc.fetchone(), (4,))
            sc.scroll(-2)
            check("scroll relative", sc.fetchone(), (3,))
            check("pg_cursors", conn.execute("SELECT name, is_scrollable FROM pg_cursors ORDER BY name").fetchall(), [("sc", True)])
    with conn.cursor(name="held", withhold=True) as hc:
        hc.execute("SELECT i FROM generate_series(1, 4) i ORDER BY i")
        check("WITH HOLD's rows after the transaction", hc.fetchall(), [(1,), (2,), (3,), (4,)])

    # Settings.
    conn.execute("SET application_name = 'psycopg test'")
    check("SET and ParameterStatus", conn.info.parameter_status("application_name"), "psycopg test")
    check("SHOW", conn.execute("SHOW application_name").fetchone(), ("psycopg test",))

    # Procedures with COMMIT and ROLLBACK (K-R8): over the protocol, an
    # autocommit CALL commits its parts; in a driver's transaction a COMMIT
    # is refused (2D000) and the transaction stays the driver's.
    conn.execute("DROP TABLE IF EXISTS proc_rows")
    conn.execute("CREATE TABLE proc_rows (a int)")
    conn.execute("CREATE OR REPLACE PROCEDURE proc_commits() LANGUAGE plpgsql AS $$ "
                 "BEGIN FOR i IN 1..4 LOOP INSERT INTO proc_rows VALUES (i); "
                 "IF i % 2 = 0 THEN COMMIT; ELSE ROLLBACK; END IF; END LOOP; END $$")
    conn.execute("CALL proc_commits()")
    check("CALL's commits", conn.execute("SELECT a FROM proc_rows ORDER BY a").fetchall(), [(2,), (4,)])
    check("idle after CALL", conn.info.transaction_status, psycopg.pq.TransactionStatus.IDLE)
    with psycopg.connect() as tx:
        check("COMMIT in the driver's transaction", sqlstate_of(tx, "CALL proc_commits()"), "2D000")
        tx.rollback()
        tx.execute("INSERT INTO proc_rows VALUES (9)")
        tx.commit()
    check("the driver's transaction after", conn.execute("SELECT count(*) FROM proc_rows").fetchone(), (3,))
    conn.execute("CREATE OR REPLACE PROCEDURE proc_fails() LANGUAGE plpgsql AS $$ "
                 "BEGIN INSERT INTO proc_rows VALUES (10); COMMIT; INSERT INTO proc_rows VALUES (11); PERFORM 1 / 0; END $$")
    check("an error after COMMIT", sqlstate_of(conn, "CALL proc_fails()"), "22012")
    check("the committed part stays", conn.execute("SELECT a FROM proc_rows WHERE a >= 10").fetchall(), [(10,)])

    conn.close()
    if failures:
        print("%d failed (%s)" % (len(failures), SERVER))
        sys.exit(1)
    print("ok (%s)" % SERVER)


main()
