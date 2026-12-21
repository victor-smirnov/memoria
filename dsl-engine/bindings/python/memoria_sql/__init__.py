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

"""Memoria's SQL engine for Python (docs/sql-capi-design.md, F2).

A DB-API 2.0 module (PEP 249). ``connect()`` of a path, ``":memory:"`` or
nothing opens the engine in this process; of a ``postgresql://`` URL or a libpq
``key=value`` string it is psycopg's ``connect`` (a server: msqld or
PostgreSQL), so a program moves between the two by its connection string.
Placeholders are psycopg's (``%s``, ``%(name)s``), values psycopg's types.
"""

import codecs
import collections
import collections.abc
import io
import datetime as _dt
import decimal
import json
import logging
import re
import threading
import uuid

from . import _native

_logger = logging.getLogger("memoria_sql")


def _locked(fn):
    # A connection's native calls one thread at a time (the engine's session is
    # one; the native module lets go of the GIL in a step). Review Q-R29: two
    # threads on one connection ran the engine at once, its state torn. An
    # RLock: a COPY stream's call on its own thread gets the engine's 55000.
    def locked(self, *args, **kwargs):
        with self._lock:
            return fn(self, *args, **kwargs)
    locked.__name__ = fn.__name__
    locked.__doc__ = fn.__doc__
    return locked

apilevel = "2.0"
threadsafety = 1
paramstyle = "pyformat"

__all__ = [
    "connect", "Connection", "Cursor", "Column", "Diagnostic",
    "Warning", "Error", "InterfaceError", "DatabaseError", "DataError", "OperationalError",
    "IntegrityError", "InternalError", "ProgrammingError", "NotSupportedError",
]


# ---- errors (PEP 249's classes, chosen by SQLSTATE's class as psycopg's)

class Warning(Exception):  # noqa: A001 (PEP 249's name)
    pass


class Diag:
    """An error's fields, as psycopg's Diagnostic."""

    def __init__(self, message, sqlstate, position, detail):
        self.message_primary = message or None
        self.message_detail = detail or None
        self.sqlstate = sqlstate or None
        self.statement_position = str(position) if position else None
        self.severity = "ERROR" if sqlstate else None


class Error(Exception):
    def __init__(self, message="", sqlstate="", position=0, detail=""):
        super().__init__(message)
        self.sqlstate = sqlstate or None
        self.pgcode = self.sqlstate
        self.pgerror = message
        self.position = position
        self.diag = Diag(message, sqlstate, position, detail)


class InterfaceError(Error):
    pass


class DatabaseError(Error):
    pass


class DataError(DatabaseError):
    pass


class OperationalError(DatabaseError):
    pass


class IntegrityError(DatabaseError):
    pass


class InternalError(DatabaseError):
    pass


class ProgrammingError(DatabaseError):
    pass


class NotSupportedError(DatabaseError):
    pass


_CLASSES = {
    "0A": NotSupportedError,
    "08": OperationalError,
    "20": ProgrammingError, "21": ProgrammingError,
    "22": DataError,
    "23": IntegrityError,
    "24": InternalError, "25": InternalError, "26": InternalError, "27": InternalError, "28": OperationalError,
    "2B": InternalError, "2D": InternalError, "2F": InternalError, "34": OperationalError,
    "38": InternalError, "39": InternalError, "3B": InternalError,
    "3D": ProgrammingError, "3F": ProgrammingError,
    "40": OperationalError,
    "42": ProgrammingError, "44": ProgrammingError,
    "53": OperationalError, "54": OperationalError, "55": OperationalError, "57": OperationalError,
    "58": OperationalError,
    "F0": InternalError, "HV": OperationalError, "P0": InternalError, "XX": InternalError,
}


def _error(message, sqlstate, position, detail=""):
    cls = _CLASSES.get((sqlstate or "")[:2], DatabaseError)
    return cls(message, sqlstate, position, detail)


# ---- values: from PostgreSQL's text, as psycopg's loaders

def _interval(text):
    try:
        return _interval_of(text)
    except (ValueError, OverflowError) as e:
        raise DataError("can't parse interval %r: %s" % (text, e)) from None


def _interval_of(text):
    # PostgreSQL's style: "1 year 2 mons 3 days 04:05:06.5", "-1 days +02:00:00".
    days = 0
    seconds = 0.0
    for num, unit in re.findall(r"([+-]?\d+) (years?|mons?|days?)", text):
        n = int(num)
        days += n * 365 if unit.startswith("year") else n * 30 if unit.startswith("mon") else n
    m = re.search(r"([+-]?)(\d+):(\d+):(\d+(?:\.\d+)?)", text)
    if m:
        seconds = int(m.group(2)) * 3600 + int(m.group(3)) * 60 + float(m.group(4))
        if m.group(1) == "-":
            seconds = -seconds
    return _dt.timedelta(days=days, seconds=seconds)


# Values Python's types do not hold (BC, after 9999, infinite) are errors, as
# psycopg's loaders' (their messages).
def _out_of_range(kind, text):
    if text.endswith(" BC") or text == "-infinity":
        return DataError("%s too small (before year 1): %r" % (kind, text))
    if text == "infinity" or len(text.split("-", 1)[0]) > 4:
        return DataError("%s too large (after year 10K): %r" % (kind, text))
    return None


def _date(text):
    e = _out_of_range("date", text)
    if e:
        raise e
    try:
        return _dt.date.fromisoformat(text)
    except ValueError as x:
        raise DataError("can't parse date %r: %s" % (text, x)) from None


def _datetime(text):
    e = _out_of_range("timestamp", text)
    if e:
        raise e
    try:
        return _dt.datetime.fromisoformat(text)
    except ValueError as x:
        raise DataError("can't parse timestamp %r: %s" % (text, x)) from None


def _time(text):
    try:
        return _dt.time.fromisoformat(text)
    except ValueError as x:
        raise DataError("can't parse time %r: %s" % (text, x)) from None


_SCALARS = {
    16: lambda t: t == "t",
    20: int, 21: int, 23: int, 26: int,
    700: float, 701: float,
    1700: decimal.Decimal,
    1082: _date, 1083: _time, 1114: _datetime, 1184: _datetime, 1186: _interval,
    114: json.loads, 3802: json.loads,
    2950: uuid.UUID,
    17: lambda t: bytes.fromhex(t[2:]) if t.startswith("\\x") else t.encode(),
}

# An array's OID -> its element's.
_ARRAYS = {
    1000: 16, 1001: 17, 1005: 21, 1007: 23, 1016: 20, 1021: 700, 1022: 701, 1231: 1700,
    1009: 25, 1015: 1043, 1014: 1042, 1003: 19, 1028: 26, 1182: 1082, 1183: 1083, 1115: 1114,
    1185: 1184, 1187: 1186, 199: 114, 3807: 3802, 2951: 2950,
    3643: 3614, 3645: 3615,   # tsvector[], tsquery[]: their elements as str
    1561: 1560, 1563: 1562,   # bit[], varbit[]: their elements as str (PB3)
}


def _parse_array(text, elem):
    # PostgreSQL's array_out: {a,"b c",NULL,{nested}}; an optional [l:u]= prefix.
    conv = _SCALARS.get(elem, lambda t: t)
    if text.startswith("["):
        text = text[text.index("=") + 1:]
    pos = 0

    def parse():
        nonlocal pos
        assert text[pos] == "{"
        pos += 1
        out = []
        if text[pos] == "}":
            pos += 1
            return out
        while True:
            if text[pos] == "{":
                out.append(parse())
            elif text[pos] == '"':
                pos += 1
                buf = []
                while text[pos] != '"':
                    if text[pos] == "\\":
                        pos += 1
                    buf.append(text[pos])
                    pos += 1
                pos += 1
                out.append(conv("".join(buf)))
            else:
                end = pos
                while text[end] not in ",}":
                    end += 1
                word = text[pos:end]
                pos = end
                out.append(None if word == "NULL" else conv(word))
            if text[pos] == ",":
                pos += 1
                continue
            pos += 1  # }
            return out

    return parse()


def _convert(oid, text):
    f = _SCALARS.get(oid)
    if f is not None:
        return f(text)
    elem = _ARRAYS.get(oid)
    if elem is not None:
        return _parse_array(text, elem)
    return text


# ---- parameters: to PostgreSQL's text

def _array_item(v):
    if v is None:
        return "NULL"
    if isinstance(v, (list, tuple)):
        return _array_text(v)
    if isinstance(v, bool):
        return "t" if v else "f"
    if isinstance(v, (int, float, decimal.Decimal)):
        return str(v)
    if isinstance(v, (bytes, bytearray)):
        s = "\\\\x" + bytes(v).hex()
        return '"' + s + '"'
    s = v if isinstance(v, str) else _adapt(v)
    return '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'


def _array_text(xs):
    return "{" + ",".join(_array_item(v) for v in xs) + "}"


def _adapt(v):
    if isinstance(v, decimal.Decimal):
        return str(v)
    if isinstance(v, _dt.datetime):
        return v.isoformat(sep=" ")
    if isinstance(v, (_dt.date, _dt.time)):
        return v.isoformat()
    if isinstance(v, _dt.timedelta):
        return "%d days %d seconds %d microseconds" % (v.days, v.seconds, v.microseconds)
    if isinstance(v, (list, tuple)):
        return _array_text(v)
    if isinstance(v, uuid.UUID):
        return str(v)
    if isinstance(v, dict):
        return json.dumps(v)
    if isinstance(v, memoryview):
        return bytes(v)
    raise ProgrammingError("cannot adapt type %r" % type(v).__name__)


_native.set_hooks(_error, _convert, _adapt, decimal.Decimal)


# ---- placeholders: psycopg's %s and %(name)s to $n, the types it declares

_PLACEHOLDER = re.compile(r"%(?:\(([^)]*)\))?(.)", re.S)


def _placeholders(query, params, literals=False):
    """The query with $n for its placeholders, and the parameters in order.
    As psycopg's: every '%' is a placeholder or '%%', in literals and comments
    too; a query without parameters is left as it is. With `literals` the
    values themselves, as SQL literals (psycopg's client-side binding: COPY
    takes no parameters)."""
    if params is None:
        return query, ()
    named = isinstance(params, collections.abc.Mapping)
    out = []
    order = []
    names = {}
    spots = []
    last = 0
    for m in _PLACEHOLDER.finditer(query):
        out.append(query[last:m.start()])
        last = m.end()
        name, kind = m.group(1), m.group(2)
        if name is None and kind == "%":
            out.append("%")
            continue
        if kind not in "sbt":
            raise ProgrammingError("only '%%s', '%%b', '%%t' are allowed as placeholders, got '%s'" % m.group(0))
        if name is not None:
            if not named:
                raise ProgrammingError("named placeholder %s with positional parameters" % m.group(0))
            if name not in names:
                if name not in params:
                    raise ProgrammingError("query parameter missing: %s" % name)
                order.append(params[name])
                names[name] = len(order)
            spots.append((len(out), names[name]))
            out.append("$%d" % names[name])
        else:
            if named:
                raise ProgrammingError("positional placeholder %s with named parameters" % m.group(0))
            order.append(None)
            spots.append((len(out), len(order)))
            out.append("$%d" % len(order))
    out.append(query[last:])
    if not named:
        params = list(params)
        if len(params) != len(order):
            raise ProgrammingError("the query has %d placeholders but %d parameters were passed" % (len(order), len(params)))
        order = params
    if literals:
        for at, n in spots:
            out[at] = _sql_literal(order[n - 1])
        return "".join(out), ()
    return "".join(out), order


def _sql_literal(v):
    if v is None:
        return "NULL"
    if isinstance(v, bool):
        return "true" if v else "false"
    if isinstance(v, int):
        return str(v)
    if isinstance(v, float):
        return repr(v) if v == v and v not in (float("inf"), float("-inf")) else "'%r'::float8" % v
    if isinstance(v, (bytes, bytearray, memoryview)):
        return "'\\x%s'::bytea" % bytes(v).hex()
    t = v if isinstance(v, str) else _adapt(v)
    if isinstance(t, bytes):
        return "'\\x%s'::bytea" % t.hex()
    return "'" + t.replace("'", "''") + "'"


def _int_oid(v, scalar=True):
    if -(2 ** 15) <= v < 2 ** 15:
        return 21
    if -(2 ** 31) <= v < 2 ** 31:
        return 23
    if -(2 ** 63) <= v < 2 ** 63:
        return 20
    return 1700


_ARRAY_OF = {21: 1005, 23: 1007, 20: 1016, 1700: 1231, 701: 1022, 16: 1000}


def _oid_of(v):
    """The type psycopg declares for a value (0: unknown, the server infers)."""
    if v is None or isinstance(v, str):
        return 0
    if isinstance(v, bool):
        return 16
    if isinstance(v, int):
        return _int_oid(v)
    if isinstance(v, float):
        return 701
    if isinstance(v, decimal.Decimal):
        return 1700
    if isinstance(v, (bytes, bytearray, memoryview)):
        return 17
    if isinstance(v, _dt.datetime):
        return 1184 if v.tzinfo is not None else 1114
    if isinstance(v, _dt.date):
        return 1082
    if isinstance(v, _dt.time):
        return 0 if v.tzinfo is not None else 1083
    if isinstance(v, _dt.timedelta):
        return 1186
    if isinstance(v, (list, tuple)) and v:
        flat = [x for x in _flatten(v) if x is not None]
        if flat and all(isinstance(x, int) and not isinstance(x, bool) for x in flat):
            return _ARRAY_OF[max((_int_oid(x) for x in flat), key=lambda o: (21, 23, 20, 1700).index(o))]
        if flat and all(isinstance(x, float) for x in flat):
            return 1022
        if flat and all(isinstance(x, bool) for x in flat):
            return 1000
    return 0


def _flatten(xs):
    for x in xs:
        if isinstance(x, (list, tuple)):
            yield from _flatten(x)
        else:
            yield x


# ---- the DB-API objects

Column = collections.namedtuple("Column", "name type_code display_size internal_size precision scale null_ok")
Column.__new__.__defaults__ = (None,) * 5


class Diagnostic:
    """A notice, as psycopg's: severity, sqlstate, message_primary, message_detail."""

    def __init__(self, severity, sqlstate, message, detail):
        self.severity = self.severity_nonlocalized = severity
        self.sqlstate = sqlstate
        self.message_primary = message
        self.message_detail = detail or None

    def __repr__(self):
        return "<Diagnostic %s %s: %s>" % (self.severity, self.sqlstate, self.message_primary)


def _copy_reader(src, size):
    """A COPY FROM STDIN's source as the native reader: a file object's
    read(size), or an iterable of str or bytes chunks (a str or bytes itself
    one chunk); str is sent as UTF-8."""
    if hasattr(src, "read"):
        def read():
            c = src.read(size)
            return _copy_chunk(c) if c else None
        return read
    it = iter([src] if isinstance(src, (str, bytes, bytearray, memoryview)) else src)

    def chunk():
        for c in it:
            c = _copy_chunk(c)
            if c:
                return c
        return None
    return chunk


def _copy_chunk(c):
    # str as UTF-8, bytes-like as they are; anything else a TypeError (review
    # Q-R29: an int n was bytes(n), n zero bytes sent).
    if isinstance(c, str):
        return c.encode()
    if isinstance(c, (bytes, bytearray, memoryview)):
        return bytes(c)
    raise TypeError("a COPY source gives str or bytes, not %s" % type(c).__name__)


def _copy_writer(dst):
    """A COPY TO STDOUT's sink as the native writer: a file object's write()
    (a text file gets str), or a callable taking bytes."""
    if hasattr(dst, "write"):
        if isinstance(dst, io.TextIOBase):
            dec = codecs.getincrementaldecoder("utf-8")()
            return lambda b: dst.write(dec.decode(b))
        return dst.write
    if callable(dst):
        return dst
    raise TypeError("a COPY TO STDOUT's sink is a file object or a callable, not %s" % type(dst).__name__)


_COPY_ESCAPES = {"\\": "\\\\", "\t": "\\t", "\n": "\\n", "\r": "\\r"}
_COPY_UNESCAPES = {"b": "\b", "f": "\f", "n": "\n", "r": "\r", "t": "\t", "v": "\v"}


def _copy_field(v):
    if v is None:
        return "\\N"
    if isinstance(v, bool):
        t = "t" if v else "f"
    elif isinstance(v, (int, float, str)):
        t = str(v)
    elif isinstance(v, (bytes, bytearray)):
        t = "\\x" + bytes(v).hex()
    else:
        t = _adapt(v)
        if isinstance(t, bytes):
            t = "\\x" + t.hex()
    return "".join(_COPY_ESCAPES.get(c, c) for c in t)


def _copy_unescape(f):
    if f == "\\N":
        return None
    if "\\" not in f:
        return f
    out, i = [], 0
    while i < len(f):
        c = f[i]
        if c == "\\" and i + 1 < len(f):
            n = f[i + 1]
            if n in "01234567":
                j = i + 1
                while j < len(f) and j < i + 4 and f[j] in "01234567":
                    j += 1
                out.append(chr(int(f[i + 1:j], 8)))
                i = j
                continue
            if n == "x" and i + 2 < len(f) and f[i + 2] in "0123456789abcdefABCDEF":
                j = i + 2
                while j < len(f) and j < i + 4 and f[j] in "0123456789abcdefABCDEF":
                    j += 1
                out.append(chr(int(f[i + 2:j], 16)))
                i = j
                continue
            out.append(_COPY_UNESCAPES.get(n, n))
            i += 2
            continue
        out.append(c)
        i += 1
    return "".join(out)


class Copy:
    """psycopg's Copy (Cursor.copy()), text and CSV rows by write_row in the
    text format; FORMAT binary's data by write() and read() only."""

    def __init__(self, cursor, statement, params):
        self._cursor = cursor
        self._statement = _placeholders(statement, params, literals=True)[0] if params is not None else statement
        self._params = None
        self._direction = 0
        self._written = []
        self._read = []
        self._lines = None

    def __enter__(self):
        conn = self._cursor.connection
        self._direction = conn._copy_direction(self._statement, self._params)
        if self._direction == 2:
            self._cursor._results = conn._run(self._statement, self._params, copy=(self._read.append, 0))
            self._cursor._at = 0
            self._cursor._set()
            self._read.reverse()
        elif self._direction != 1:
            raise ProgrammingError("the statement is not a COPY FROM STDIN or TO STDOUT")
        return self

    def __exit__(self, kind, exc, tb):
        if self._direction != 1:
            return False
        conn = self._cursor.connection
        if exc is not None:
            # psycopg's CopyFail: the COPY fails with the exception's text,
            # the exception goes on.
            def fail():
                raise exc
            try:
                conn._run(self._statement, self._params, copy=(fail, 0))
            except Error:
                pass
            return False
        self._cursor._results = conn._run(self._statement, self._params, copy=(iter(self._written), 0))
        self._cursor._at = 0
        self._cursor._set()
        return False

    # FROM STDIN
    def write(self, buffer):
        if self._direction != 1:
            raise ProgrammingError("write() needs a COPY FROM STDIN")
        b = buffer.encode() if isinstance(buffer, str) else bytes(buffer)
        if b:
            self._written.append(b)

    def write_row(self, row):
        self.write("\t".join(_copy_field(v) for v in row) + "\n")

    # TO STDOUT
    def read(self):
        if self._direction != 2:
            raise ProgrammingError("read() needs a COPY TO STDOUT")
        return self._read.pop() if self._read else b""

    def __iter__(self):
        while True:
            b = self.read()
            if not b:
                return
            yield b

    def read_row(self):
        if self._lines is None:
            text = b"".join(iter(self.read, b"")).decode()
            self._lines = text.split("\n")[:-1][::-1]
        if not self._lines:
            return None
        return tuple(_copy_unescape(f) for f in self._lines.pop().split("\t"))

    def rows(self):
        while True:
            r = self.read_row()
            if r is None:
                return
            yield r


class _Result:
    __slots__ = ("description", "rows", "tag", "rowcount")

    def __init__(self, columns, rows, tag, changes):
        self.description = [Column(name, oid) for name, oid in columns] if columns else None
        self.rows = rows
        self.tag = tag
        word = tag.rsplit(" ", 1)[-1] if tag else ""
        self.rowcount = int(word) if word.isdigit() else (changes if changes else -1)


class Cursor:
    """A client-side cursor: a statement's rows are kept at execute()."""

    def __init__(self, conn):
        self.connection = conn
        self.arraysize = 1
        self._results = []
        self._at = 0
        self._result = None
        self._row = 0
        self.closed = False

    # PEP 249
    @property
    def description(self):
        return self._result.description if self._result else None

    @property
    def rowcount(self):
        return self._result.rowcount if self._result else -1

    @property
    def statusmessage(self):
        return self._result.tag if self._result else None

    @property
    def rownumber(self):
        return self._row if self._result and self._result.rows is not None else None

    lastrowid = None

    def execute(self, query, params=None):
        if self.closed:
            raise InterfaceError("the cursor is closed")
        self._results = self.connection._run(query, params)
        self._at = 0
        self._set()
        return self

    def executemany(self, query, params_seq):
        total = 0
        for params in params_seq:
            self.execute(query, params)
            if self.rowcount > 0:
                total += self.rowcount
        if self._result is not None:
            self._result.rowcount = total
        return self

    def _set(self):
        self._result = self._results[self._at] if self._at < len(self._results) else None
        self._row = 0

    def nextset(self):
        if self._at + 1 >= len(self._results):
            return None
        self._at += 1
        self._set()
        return True

    def _rows(self):
        if self._result is None or self._result.description is None:
            raise ProgrammingError("the last operation didn't produce a result")
        return self._result.rows

    def fetchone(self):
        rows = self._rows()
        if self._row >= len(rows):
            return None
        self._row += 1
        return rows[self._row - 1]

    def fetchmany(self, size=None):
        rows = self._rows()
        size = self.arraysize if size is None else size
        r = rows[self._row:self._row + size]
        self._row += len(r)
        return r

    def fetchall(self):
        rows = self._rows()
        r = rows[self._row:]
        self._row = len(rows)
        return r

    def __iter__(self):
        while True:
            r = self.fetchone()
            if r is None:
                return
            yield r

    # psycopg2's COPY (docs/sql-copy-design.md)
    def copy_expert(self, sql, file, size=8192):
        """Run a COPY ... FROM STDIN with `file` as its data (a file object, or
        an iterable of str or bytes chunks), or a COPY ... TO STDOUT into
        `file` (a file object, or a callable taking bytes). An exception of
        the file ends the COPY (57014, the exception its __cause__)."""
        if self.closed:
            raise InterfaceError("the cursor is closed")
        self._results = self.connection._run(sql, None, copy=(file, size))
        self._at = 0
        self._set()

    def copy(self, statement, params=None):
        """psycopg's: `with cur.copy("COPY t FROM STDIN") as cp: cp.write(...)`
        or `cp.write_row(row)`; `with cur.copy("COPY t TO STDOUT") as cp:` and
        iterate it (bytes), cp.read(), cp.rows(), cp.read_row(). The data
        written is sent when the block ends (the engine reads it then); TO
        STDOUT's is read when it starts."""
        if self.closed:
            raise InterfaceError("the cursor is closed")
        return Copy(self, statement, params)

    def setinputsizes(self, sizes):
        pass

    def setoutputsize(self, size, column=None):
        pass

    def close(self):
        self.closed = True
        self._results = []
        self._result = None

    def __enter__(self):
        return self

    def __exit__(self, *exc):
        self.close()


class _Transaction:
    """conn.transaction(): BEGIN/COMMIT outside a transaction, a savepoint inside."""

    def __init__(self, conn):
        self.conn = conn
        self.savepoint = None

    def __enter__(self):
        c = self.conn
        if c.transaction_status == "I":
            c._simple("BEGIN")
        else:
            c._savepoints += 1
            self.savepoint = "_memoria_sp_%d" % c._savepoints
            c._simple("SAVEPOINT " + self.savepoint)
        return self

    def __exit__(self, kind, value, tb):
        c = self.conn
        if self.savepoint:
            if kind is None:
                c._simple("RELEASE SAVEPOINT " + self.savepoint)
            else:
                c._simple("ROLLBACK TO SAVEPOINT " + self.savepoint)
            c._savepoints -= 1
        else:
            c._simple("COMMIT" if kind is None else "ROLLBACK")
        return False


class Connection:
    """An embedded database: in a transaction from its first statement until
    commit() or rollback(), unless autocommit."""

    Warning = Warning
    Error = Error
    InterfaceError = InterfaceError
    DatabaseError = DatabaseError
    DataError = DataError
    OperationalError = OperationalError
    IntegrityError = IntegrityError
    InternalError = InternalError
    ProgrammingError = ProgrammingError
    NotSupportedError = NotSupportedError

    def __init__(self, path=None, autocommit=False):
        self._db = _native.open(path)
        self._lock = threading.RLock()
        self.autocommit = autocommit
        self._notice_handlers = []
        self._savepoints = 0
        self.closed = False

    def _check(self):
        if self.closed:
            raise InterfaceError("the connection is closed")

    @_locked
    def _statement(self, data, offset):
        return self._db.prepare(data, offset)

    @_locked
    def _simple(self, sql):
        self._check()
        self._db.exec(sql)

    @_locked
    def _copy_direction(self, query, params):
        self._check()
        text, _ = _placeholders(query, params)
        st, _ = self._db.prepare(text.encode(), 0, ())
        if st is None:
            return 0
        try:
            return st.copy_direction()
        finally:
            st.close()

    @_locked
    def _run(self, query, params, copy=None):
        self._check()
        text, values = _placeholders(query, params)
        if not self.autocommit and self._db.status() == "I":
            self._db.exec("BEGIN")
        data = text.encode()
        types = [_oid_of(v) for v in values]
        offset = 0
        results = []
        while True:
            st, nxt = self._db.prepare(data, offset, types if not results else ())
            if st is None:
                break
            try:
                if params is not None and not results:
                    # psycopg's: refused before anything runs (review Q-R10:
                    # the first statement had run).
                    try:
                        more, _ = self._db.prepare(data, nxt, ())
                    except Error:
                        more = True
                    if more is not None:
                        if more is not True:
                            more.close()
                        raise ProgrammingError("cannot insert multiple commands into a prepared statement", "42601")
                if values or st.param_count():
                    st.bind(values)
                if copy is not None:
                    direction = st.copy_direction()
                    if direction == 1:
                        st.copy_streams(copy[0] if callable(copy[0]) else _copy_reader(copy[0], copy[1]), None)
                    elif direction == 2:
                        st.copy_streams(None, copy[0] if copy[1] == 0 else _copy_writer(copy[0]))
                try:
                    rows = st.run()
                except Error as e:
                    # A COPY stream's KeyboardInterrupt or SystemExit is raised
                    # as itself, not as the statement's error (review Q-R29).
                    if e.__cause__ is not None and not isinstance(e.__cause__, Exception):
                        raise e.__cause__ from None
                    raise
                columns = st.columns()
                results.append(_Result(columns, rows if columns else None, st.tag(), st.changes()))
                notices = st.notices()
            finally:
                st.close()
            for n in notices:
                d = Diagnostic(*n)
                for h in self._notice_handlers:
                    # psycopg's: a handler's exception is logged, the
                    # statement's result kept (review Q-R29: it was raised
                    # after the statement had run).
                    try:
                        h(d)
                    except Exception as ex:
                        _logger.exception("error processing notice callback '%s': %s", h, ex)
            offset = nxt
        if not results:
            results.append(_Result(None, None, "", 0))
        return results

    def cursor(self):
        self._check()
        return Cursor(self)

    def execute(self, query, params=None):
        return self.cursor().execute(query, params)

    @_locked
    def commit(self):
        self._check()
        if self._db.status() != "I":
            self._db.exec("COMMIT")

    @_locked
    def rollback(self):
        self._check()
        if self._db.status() != "I":
            self._db.exec("ROLLBACK")

    def transaction(self):
        self._check()
        return _Transaction(self)

    @_locked
    def checkpoint(self):
        """The database to its file (outside a transaction)."""
        self._check()
        self._db.checkpoint()

    @property
    def transaction_status(self):
        """'I' idle, 'T' in a transaction, 'E' in a failed one."""
        with self._lock:
            return self._db.status()

    def add_notice_handler(self, fn):
        self._notice_handlers.append(fn)

    def remove_notice_handler(self, fn):
        self._notice_handlers.remove(fn)

    @_locked
    def close(self):
        if self.closed:
            return
        try:
            self._db.close()
        except Error as e:
            # Refused inside a COPY stream's call (55000): still open (review
            # Q-R29: it was marked closed, its handle lost and never closed).
            if e.sqlstate != "55000":
                self.closed = True
            raise
        self.closed = True

    def __enter__(self):
        return self

    def __exit__(self, kind, value, tb):
        if not self.closed:
            if kind is None:
                self.commit()
            else:
                self.rollback()
            self.close()
        return False

    def __del__(self):
        try:
            self.close()
        except Exception:
            pass


_REMOTE = re.compile(r"^\s*(postgres(ql)?://|[A-Za-z_]+\s*=)")


def connect(target=None, *, autocommit=False, **kwargs):
    """A connection: the engine in this process for None, ":memory:" or a
    path; psycopg's for a postgresql:// URL or a key=value string."""
    if target is not None and _REMOTE.match(target):
        import psycopg
        return psycopg.connect(target, autocommit=autocommit, **kwargs)
    if kwargs:
        raise InterfaceError("unknown arguments for the embedded engine: " + ", ".join(sorted(kwargs)))
    path = None if target in (None, "", ":memory:") else target
    return Connection(path, autocommit)


def version():
    """libmsql's version."""
    return _native.version()
