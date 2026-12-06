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

# V4's Python clients (docs/sql-testing-plan.md): each value of matrix.tsv
# written as a literal, read back as the client's value, written again as a
# parameter, the two compared on the server. tests/values/run.py compares the
# lines with the same client's against PostgreSQL.
#
#   values.py BACKEND MATRIX
#
# BACKEND: psycopg-text, psycopg-binary, psycopg-raw (every type's text),
# asyncpg (the PG* variables); package (memoria_sql in memory, its directory in
# MEMORIA_PY); capi (libmsql in memory through ctypes, its path in MSQL_LIB).

import asyncio
import ctypes
import datetime as dt
import hashlib
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from matrix import read_matrix, table_types  # noqa: E402

BACKEND, MATRIX = sys.argv[1:3]


class Failed(Exception):
    def __init__(self, what):
        super().__init__(what)
        self.what = what


def failure(e):
    state = getattr(e, "sqlstate", None)
    if state:
        return "ERROR " + state
    return "CLIENT %s: %s" % (type(e).__name__, str(e).splitlines()[0] if str(e) else "")


def show(v):
    if isinstance(v, (str, bytes, bytearray, memoryview)):
        b = bytes(v) if not isinstance(v, str) else v.encode()
        if len(b) > 200:
            return "%s len=%d sha1=%s" % (type(v).__name__, len(v), hashlib.sha1(b).hexdigest()[:16])
        return repr(bytes(v) if isinstance(v, memoryview) else v)
    if isinstance(v, (list, tuple)):
        return "[" + ", ".join(show(x) for x in v) + "]"
    if isinstance(v, (dt.datetime, dt.date, dt.time)):
        return type(v).__name__ + " " + v.isoformat()
    return repr(v)


# ---- backends: run(sql, params) -> (value of the first column of the first
# row or None, the column's type OID or None); raise for an error.

class DbApi:
    placeholder = "%s"

    def __init__(self, conn, binary=False):
        self.conn = conn
        self.binary = binary

    def run(self, sql, params=None):
        cur = self.conn.cursor(binary=True) if self.binary else self.conn.cursor()
        cur.execute(sql, params)
        if cur.description is None:
            return None, None
        row = cur.fetchone()
        return (row[0] if row else None), cur.description[0].type_code


def psycopg_backend(kind):
    import psycopg
    conn = psycopg.connect(autocommit=True)
    if kind == "raw":
        class Raw(psycopg.adapt.Loader):
            def load(self, data):
                return bytes(data).decode()

        for oid in range(1, 6000):
            conn.adapters.register_loader(oid, Raw)
    return DbApi(conn, kind == "binary")


class AsyncPg:
    placeholder = "$1"

    def __init__(self):
        import asyncpg
        self.loop = asyncio.new_event_loop()
        self.conn = self.loop.run_until_complete(asyncpg.connect())

    def run(self, sql, params=None):
        async def go():
            st = await self.conn.prepare(sql)
            rows = await st.fetch(*(params or ()))
            attrs = st.get_attributes()
            if not attrs:
                return None, None
            return (rows[0][0] if rows else None), attrs[0].type.oid
        return self.loop.run_until_complete(go())


class CApi:
    placeholder = "$1"

    def __init__(self, lib):
        L = self.L = ctypes.CDLL(lib)
        vp, cp, sz = ctypes.c_void_p, ctypes.c_char_p, ctypes.c_size_t
        L.msql_open.argtypes = [cp, ctypes.POINTER(vp)]
        L.msql_prepare.argtypes = [vp, cp, sz, ctypes.POINTER(vp), ctypes.POINTER(cp)]
        L.msql_sqlstate.argtypes = [vp]
        L.msql_sqlstate.restype = cp
        L.msql_stmt_sqlstate.argtypes = [vp]
        L.msql_stmt_sqlstate.restype = cp
        L.msql_bind_text.argtypes = [vp, ctypes.c_int, cp, sz]
        L.msql_bind_null.argtypes = [vp, ctypes.c_int]
        L.msql_step.argtypes = [vp]
        L.msql_finalize.argtypes = [vp]
        L.msql_column_count.argtypes = [vp]
        L.msql_column_type.argtypes = [vp, ctypes.c_int]
        L.msql_column_type.restype = ctypes.c_uint32
        L.msql_column_text.argtypes = [vp, ctypes.c_int, ctypes.POINTER(sz)]
        L.msql_column_text.restype = ctypes.c_void_p
        L.msql_column_null.argtypes = [vp, ctypes.c_int]
        self.db = vp()
        if L.msql_open(None, ctypes.byref(self.db)) != 0:
            raise SystemExit("msql_open failed")

    def run(self, sql, params=None):
        L, st = self.L, ctypes.c_void_p()
        if L.msql_prepare(self.db, sql.encode(), ctypes.c_size_t(-1).value, ctypes.byref(st), None) != 0:
            raise Failed("ERROR " + L.msql_sqlstate(self.db).decode())
        try:
            for n, p in enumerate(params or (), 1):
                if p is None:
                    L.msql_bind_null(st, n)
                else:
                    b = p.encode()
                    L.msql_bind_text(st, n, b, len(b))
            r = L.msql_step(st)
            if r == 1:  # MSQL_ERROR
                raise Failed("ERROR " + L.msql_stmt_sqlstate(st).decode())
            if L.msql_column_count(st) == 0:
                return None, None
            oid = L.msql_column_type(st, 0)
            if r != 100 or L.msql_column_null(st, 0):
                return None, oid
            n = ctypes.c_size_t()
            p = L.msql_column_text(st, 0, ctypes.byref(n))
            return ctypes.string_at(p, n.value).decode(), oid
        finally:
            L.msql_finalize(st)


def backend():
    if BACKEND.startswith("psycopg-"):
        return psycopg_backend(BACKEND[8:])
    if BACKEND == "asyncpg":
        return AsyncPg()
    if BACKEND == "package":
        sys.path.insert(0, os.environ["MEMORIA_PY"])
        import memoria_sql
        return DbApi(memoria_sql.connect(":memory:", autocommit=True))
    if BACKEND == "capi":
        return CApi(os.environ["MSQL_LIB"])
    raise SystemExit("unknown backend " + BACKEND)


def main():
    db = backend()
    ph = db.placeholder

    def attempt(sql, params=None):
        try:
            return db.run(sql, params), None
        except Failed as e:
            return None, e.what
        except Exception as e:  # noqa: BLE001 (a driver's error of any class is a result)
            return None, failure(e)

    for k, (typ, values) in enumerate(table_types(read_matrix(MATRIX))):
        _, err = attempt("CREATE TABLE v%d(id int, x %s)" % (k, typ))
        if err:
            print("%s create: %s" % (typ, err))
            continue
        attempt("CREATE TABLE w%d(id int, x %s)" % (k, typ))
        oid = None
        for i, lit in values:
            key = "#%d %s" % (i, typ)
            _, err = attempt("INSERT INTO v%d VALUES (%d, %s)" % (k, i, lit))
            print("%s in: %s" % (key, err or "ok"))
            if err:
                continue
            got, err = attempt("SELECT x FROM v%d WHERE id = %d" % (k, i))
            if err:
                print("%s out: %s" % (key, err))
                continue
            value, oid = got
            print("%s out: %s" % (key, show(value)))
            _, err = attempt("INSERT INTO w%d VALUES (%d, %s)" % (k, i, ph), (value,))
            if err:
                print("%s back: %s" % (key, err))
                continue
            got, err = attempt("SELECT CASE WHEN v.x::text IS NOT DISTINCT FROM w.x::text THEN 'same' ELSE w.x::text END "
                               "FROM v%d v JOIN w%d w ON v.id = w.id WHERE v.id = %d" % (k, k, i))
            if not err:
                err = "same" if got[0] == "same" else show(got[0])
            print("%s back: %s" % (key, err))
        print("%s oid: %s" % (typ, oid))


main()
