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

# asyncpg (a protocol implementation of its own: the extended protocol, binary
# formats both ways) against a server: msqld or PostgreSQL, the same
# expectations (tests/drivers/run.py). Connection from the PG* variables.

import asyncio
import datetime as dt
import decimal
import os
import sys

import asyncpg

SERVER = os.environ["SERVER"]
failures = []


def check(what, got, expected):
    if got != expected:
        failures.append(what)
        print("FAILED %s: got %r, expected %r" % (what, got, expected))


async def sqlstate_of(conn, sql, *args):
    try:
        await conn.execute(sql, *args)
    except asyncpg.PostgresError as e:
        return e.sqlstate
    return None


UTC = dt.timezone.utc
ROW = (1, True, 7, 70000, 7000000000, 1.5, 2.25, decimal.Decimal("12345.67"), "text ünïcödé 日本", "varchar", "ab ",
       b"\x00\x01\xff", dt.date(2026, 12, 5), dt.time(10, 11, 12, 345678), dt.datetime(2026, 12, 5, 10, 11, 12, 500000),
       dt.datetime(2026, 12, 5, 10, 11, 12, tzinfo=UTC), dt.timedelta(days=3, hours=4, minutes=5))
COLUMNS = ("id int PRIMARY KEY, b boolean, i2 smallint, i4 integer, i8 bigint, f4 real, f8 double precision, "
           "n numeric(10,2), t text, v varchar(20), c char(3), y bytea, d date, tm time, ts timestamp, tz timestamptz, iv interval")


async def main():
    conn = await asyncpg.connect()
    check("server_encoding", conn.get_settings().server_encoding, "UTF8")

    await conn.execute("DROP TABLE IF EXISTS all_types")
    await conn.execute("CREATE TABLE all_types(%s)" % COLUMNS)
    await conn.execute("INSERT INTO all_types VALUES (%s)" % ", ".join("$%d" % (i + 1) for i in range(len(ROW))), *ROW)
    row = await conn.fetchrow("SELECT * FROM all_types")
    check("row of every type", tuple(row), ROW)
    check("columns", list(row.keys()), ["id", "b", "i2", "i4", "i8", "f4", "f8", "n", "t", "v", "c", "y", "d", "tm", "ts", "tz", "iv"])

    st = await conn.prepare("SELECT * FROM all_types WHERE id = $1")
    check("statement's parameter types", [t.name for t in st.get_parameters()], ["int4"])
    check("statement's columns", [(a.name, a.type.name) for a in st.get_attributes()][:4],
          [("id", "int4"), ("b", "bool"), ("i2", "int2"), ("i4", "int4")])
    check("prepared fetch", tuple(await st.fetchrow(1)), ROW)
    check("prepared again", await st.fetchval(2), None)

    await conn.execute("INSERT INTO all_types(id) VALUES (3)")
    check("nulls", tuple(await conn.fetchrow("SELECT * FROM all_types WHERE id = 3")), (3,) + (None,) * (len(ROW) - 1))
    check("parameter arithmetic", tuple(await conn.fetchrow("SELECT $1::int + 1, $2 || 'b', $3::numeric * 2", 41, "a", decimal.Decimal("1.25"))),
          (42, "ab", decimal.Decimal("2.50")))
    check("status of a statement", await conn.execute("UPDATE all_types SET t = 'x' WHERE id >= 1"), "UPDATE 2")
    check("returning", [tuple(r) for r in await conn.fetch("DELETE FROM all_types WHERE id = 3 RETURNING id, t")], [(3, "x")])

    await conn.executemany("INSERT INTO all_types(id, i4) VALUES ($1, $2)", [(i, i * 2) for i in range(100, 1100)])
    rows = await conn.fetch("SELECT id, i4 FROM all_types WHERE id >= 100 ORDER BY id")
    check("executemany and 1000 rows", (len(rows), tuple(rows[0]), tuple(rows[-1])), (1000, (100, 200), (1099, 2198)))

    # A cursor: a portal read in parts (Execute's row limit).
    async with conn.transaction():
        cur = await conn.cursor("SELECT g FROM generate_series(1, 10) g")
        parts = [await cur.fetch(4), await cur.fetch(4), await cur.fetch(4)]
        check("cursor in parts", [[r[0] for r in p] for p in parts], [[1, 2, 3, 4], [5, 6, 7, 8], [9, 10]])
        total = 0
        async for r in conn.cursor("SELECT g FROM generate_series(1, 5000) g", prefetch=333):
            total += r[0]
        check("cursor iterated", total, 5000 * 5001 // 2)

    # Transactions, savepoints.
    async with conn.transaction():
        await conn.execute("INSERT INTO all_types(id) VALUES (21)")
        try:
            async with conn.transaction():
                await conn.execute("INSERT INTO all_types(id) VALUES (22)")
                raise RuntimeError("roll back to the savepoint")
        except RuntimeError:
            pass
    check("savepoint", [r[0] for r in await conn.fetch("SELECT id FROM all_types WHERE id IN (21, 22)")], [21])
    try:
        async with conn.transaction():
            await conn.execute("DELETE FROM all_types")
            raise RuntimeError("roll back")
    except RuntimeError:
        pass
    check("rollback", await conn.fetchval("SELECT count(*) FROM all_types WHERE id = 21"), 1)

    check("undefined table", await sqlstate_of(conn, "SELECT * FROM nope"), "42P01")
    check("undefined column", await sqlstate_of(conn, "SELECT nope FROM all_types"), "42703")
    check("unique violation", await sqlstate_of(conn, "INSERT INTO all_types(id) VALUES (1)"), "23505")
    check("not null violation", await sqlstate_of(conn, "INSERT INTO all_types(id) VALUES ($1)", None), "23502")
    check("division by zero", await sqlstate_of(conn, "SELECT 1 / $1", 0), "22012")
    try:
        await conn.execute("INSERT INTO all_types(id) VALUES (1)")
    except asyncpg.UniqueViolationError as e:
        check("error class", type(e).__name__, "UniqueViolationError")
    check("usable after errors", await conn.fetchval("SELECT 1"), 1)

    check("several statements", await conn.execute("SELECT 1; SELECT 2"), "SELECT 1")

    # Arrays: asyncpg reads an array type's element from pg_type (its
    # introspection query, docs/sql-pg-compat-design.md, P-d) before it binds one.
    check("int[] bound", await conn.fetchval("SELECT $1::int[]", [1, None, 3]), [1, None, 3])
    check("text[] bound", await conn.fetchval("SELECT array_length($1::text[], 1)", ["a", "b c"]), 2)
    check("arrays read", list(await conn.fetchrow("SELECT ARRAY[1.5, 2.25]::numeric[], ARRAY['x', NULL]")),
          [[decimal.Decimal("1.5"), decimal.Decimal("2.25")], ["x", None]])
    check("unnest of a list", [r[0] for r in await conn.fetch("SELECT unnest($1::int8[]) ORDER BY 1", [3, 1, 2])], [1, 2, 3])
    check("a record", tuple(await conn.fetchval("SELECT ROW(1, 'a'::text)")), (1, "a"))
    await conn.execute("SET application_name = 'asyncpg test'")
    check("SHOW", await conn.fetchval("SHOW application_name"), "asyncpg test")

    await conn.close()
    if failures:
        print("%d failed (%s)" % (len(failures), SERVER))
        sys.exit(1)
    print("ok (%s)" % SERVER)


asyncio.run(main())
