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

# msqld against a client of the protocol written here (docs/msql-design.md, M-c):
# what a driver does, message by message. The simple and the extended protocol,
# text and binary formats, implicit transactions, the transaction lock and its
# timeout, CancelRequest, a connection that ends in a transaction, SCRAM, TLS,
# the database file kept across a restart.
#
#   msqld_test.py MSQLD WORKDIR

import hashlib
import hmac
import base64
import os
import signal
import socket
import ssl
import struct
import subprocess
import sys
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
os.makedirs(WORK, exist_ok=True)
failures = []


def check(cond, what):
    if not cond:
        failures.append(what)
        sys.stderr.write("FAILED: %s\n" % what)


class Server:
    def __init__(self, *args):
        self.p = subprocess.Popen([MSQLD, "--listen", "127.0.0.1:0", *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        line = self.p.stdout.readline()
        if "listening on" not in line:
            sys.stderr.write("msqld did not start: %r %s\n" % (line, self.p.stderr.read()))
            sys.exit(1)
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=30)
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.p.stderr.read()))


class PgError(Exception):
    def __init__(self, fields):
        super().__init__(fields.get("M"))
        self.fields = fields
        self.code = fields.get("C")


class Client:
    """PostgreSQL's protocol 3.0, enough for the tests: blocking, message by message."""

    def __init__(self, port, user="tester", password=None, tls=False, params=None):
        self.notices = []
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=20)
        self.buf = b""
        self.status = {}
        if tls:
            self.sock.sendall(struct.pack("!ii", 8, 80877103))
            answer = self.sock.recv(1)
            if answer != b"S":
                raise RuntimeError("TLS refused: %r" % answer)
            ctx = ssl.create_default_context()
            ctx.check_hostname = False
            ctx.verify_mode = ssl.CERT_NONE
            self.sock = ctx.wrap_socket(self.sock)
        body = struct.pack("!i", 196608)
        for k, v in dict({"user": user, "database": "db"}, **(params or {})).items():
            body += k.encode() + b"\0" + v.encode() + b"\0"
        body += b"\0"
        self.sock.sendall(struct.pack("!i", len(body) + 4) + body)
        self.auth(password)

    def send(self, t, body=b""):
        self.sock.sendall(t + struct.pack("!i", len(body) + 4) + body)

    def recv(self):
        while len(self.buf) < 5 or len(self.buf) < 1 + struct.unpack("!i", self.buf[1:5])[0]:
            d = self.sock.recv(65536)
            if not d:
                raise EOFError("the server closed the connection")
            self.buf += d
        n = struct.unpack("!i", self.buf[1:5])[0]
        t, body = self.buf[0:1], self.buf[5:1 + n]
        self.buf = self.buf[1 + n:]
        return t, body

    @staticmethod
    def fields(body):
        f = {}
        for part in body.split(b"\0"):
            if part:
                f[chr(part[0])] = part[1:].decode()
        return f

    def auth(self, password):
        while True:
            t, b = self.recv()
            if t == b"R":
                kind = struct.unpack("!i", b[:4])[0]
                if kind == 10:
                    self.scram(password)
            elif t == b"S":
                k, v, _ = b.split(b"\0")
                self.status[k.decode()] = v.decode()
            elif t == b"K":
                self.pid, self.key = struct.unpack("!ii", b)
            elif t == b"E":
                raise PgError(self.fields(b))
            elif t == b"Z":
                self.txn = b.decode()
                return

    def scram(self, password):
        nonce = base64.b64encode(os.urandom(18)).decode()
        first_bare = "n=,r=" + nonce
        first = ("n,," + first_bare).encode()
        self.send(b"p", b"SCRAM-SHA-256\0" + struct.pack("!i", len(first)) + first)
        t, b = self.recv()
        if t == b"E":
            raise PgError(self.fields(b))
        server_first = b[4:].decode()
        attrs = dict(a.split("=", 1) for a in server_first.split(","))
        salted = hashlib.pbkdf2_hmac("sha256", password.encode(), base64.b64decode(attrs["s"]), int(attrs["i"]))
        client_key = hmac.new(salted, b"Client Key", "sha256").digest()
        stored = hashlib.sha256(client_key).digest()
        without_proof = "c=biws,r=" + attrs["r"]
        auth_message = ",".join([first_bare, server_first, without_proof]).encode()
        proof = bytes(a ^ b for a, b in zip(client_key, hmac.new(stored, auth_message, "sha256").digest()))
        self.send(b"p", (without_proof + ",p=" + base64.b64encode(proof).decode()).encode())
        t, b = self.recv()
        if t == b"E":
            raise PgError(self.fields(b))
        server_key = hmac.new(salted, b"Server Key", "sha256").digest()
        expected = base64.b64encode(hmac.new(server_key, auth_message, "sha256").digest()).decode()
        check(b[4:].decode() == "v=" + expected, "the server's SCRAM signature")

    # The results of a simple query: [(columns, rows, tag)], the error if one.
    def query(self, sql):
        self.notices = []
        self.send(b"Q", sql.encode() + b"\0")
        return self.results()

    def results(self):
        out, cols, rows, err = [], None, [], None
        while True:
            t, b = self.recv()
            if t == b"T":
                cols, rows = self.row_description(b), []
            elif t == b"D":
                rows.append(self.data_row(b))
            elif t == b"C":
                out.append((cols, rows, b[:-1].decode()))
                cols, rows = None, []
            elif t == b"s":
                out.append((cols, rows, "SUSPENDED"))
                rows = []
            elif t == b"I":
                out.append((None, [], "EMPTY"))
            elif t == b"E":
                err = PgError(self.fields(b))
            elif t == b"N":
                self.notices.append(self.fields(b))
            elif t == b"S":
                k, v, _ = b.split(b"\0")
                self.status[k.decode()] = v.decode()
            elif t == b"Z":
                self.txn = b.decode()
                return out, err
            elif t == b"t":
                out.append((None, [], "PARAMS %s" % list(struct.unpack("!%di" % struct.unpack("!h", b[:2])[0], b[2:]))))
            elif t in (b"1", b"2", b"3", b"n"):
                out.append((None, [], {b"1": "PARSE", b"2": "BIND", b"3": "CLOSE", b"n": "NODATA"}[t]))

    @staticmethod
    def row_description(b):
        n = struct.unpack("!h", b[:2])[0]
        at, cols = 2, []
        for _ in range(n):
            z = b.index(b"\0", at)
            name = b[at:z].decode()
            _, _, oid, size, mod, fmt = struct.unpack("!ihihih", b[z + 1:z + 19])
            cols.append((name, oid, fmt))
            at = z + 19
        return cols

    @staticmethod
    def data_row(b):
        n = struct.unpack("!h", b[:2])[0]
        at, vals = 2, []
        for _ in range(n):
            ln = struct.unpack("!i", b[at:at + 4])[0]
            at += 4
            if ln < 0:
                vals.append(None)
            else:
                vals.append(b[at:at + ln])
                at += ln
        return vals

    def parse(self, sql, name="", types=()):
        self.send(b"P", name.encode() + b"\0" + sql.encode() + b"\0" + struct.pack("!h", len(types)) + b"".join(struct.pack("!i", t) for t in types))

    def bind(self, params=(), name="", portal="", param_formats=(), result_formats=()):
        b = portal.encode() + b"\0" + name.encode() + b"\0" + struct.pack("!h", len(param_formats))
        b += b"".join(struct.pack("!h", f) for f in param_formats)
        b += struct.pack("!h", len(params))
        for p in params:
            if p is None:
                b += struct.pack("!i", -1)
            else:
                p = p if isinstance(p, bytes) else str(p).encode()
                b += struct.pack("!i", len(p)) + p
        b += struct.pack("!h", len(result_formats)) + b"".join(struct.pack("!h", f) for f in result_formats)
        self.send(b"B", b)

    def describe(self, kind, name=""):
        self.send(b"D", kind + name.encode() + b"\0")

    def execute(self, portal="", max_rows=0):
        self.send(b"E", portal.encode() + b"\0" + struct.pack("!i", max_rows))

    def close_stmt(self, name):
        self.send(b"C", b"S" + name.encode() + b"\0")

    def sync(self):
        self.send(b"S")
        return self.results()

    def terminate(self):
        self.send(b"X")
        self.sock.close()


def rows_of(res, i=-1):
    return [[None if v is None else v.decode() for v in r] for r in res[i][1]]


def simple_and_text(port):
    c = Client(port, params={"application_name": "msqld_test", "DateStyle": "ISO", "TimeZone": "Europe/Moscow", "extra_float_digits": "3"})
    check(c.status.get("server_version", "").endswith("(Memoria SQL)"), "server_version reported: %s" % c.status)
    check(c.status.get("application_name") == "msqld_test", "application_name reported")
    check(c.status.get("DateStyle") == "ISO, MDY", "DateStyle normalized: %s" % c.status.get("DateStyle"))
    check(c.status.get("TimeZone") == "Europe/Moscow", "TimeZone kept")
    check(c.status.get("session_authorization") == "tester", "session_authorization is the user")
    check(c.txn == "I", "idle after startup")

    res, err = c.query("CREATE TABLE t(id int PRIMARY KEY, s text, n numeric(10,2), d date, ts timestamp, f float8, b bytea, ok boolean, iv interval)")
    check(err is None and res[0][2] == "CREATE TABLE", "CREATE TABLE: %s %s" % (res, err))
    res, err = c.query("INSERT INTO t VALUES (1, 'one', 1.50, '2026-12-05', '2026-12-05 10:11:12.5', 0.25, '\\x01ff', true, '1 day 02:00:00'), "
                       "(2, NULL, -3.25, NULL, NULL, NULL, NULL, false, NULL)")
    check(err is None and res[0][2] == "INSERT 0 2", "INSERT: %s %s" % (res, err))
    res, err = c.query("SELECT id, s, n, d, ts, f, b, ok, iv FROM t ORDER BY id")
    cols = res[0][0]
    check([x[1] for x in cols] == [23, 25, 1700, 1082, 1114, 701, 17, 16, 1186], "result type OIDs: %s" % cols)
    check(rows_of(res) == [["1", "one", "1.50", "2026-12-05", "2026-12-05 10:11:12.5", "0.25", "\\x01ff", "t", "1 day 02:00:00"],
                           ["2", None, "-3.25", None, None, None, None, "f", None]], "rows as text: %s" % rows_of(res))
    check(res[0][2] == "SELECT 2", "SELECT's tag")

    # Several statements: one implicit transaction; an error rolls back the earlier ones.
    res, err = c.query("INSERT INTO t(id) VALUES (10); INSERT INTO t(id) VALUES (1); INSERT INTO t(id) VALUES (11)")
    check(err is not None and err.code == "23505", "a duplicate key: %s" % (err and err.fields))
    res, err = c.query("SELECT count(*) FROM t WHERE id >= 10")
    check(rows_of(res) == [["0"]], "the implicit transaction rolled back: %s" % rows_of(res))
    check(c.txn == "I", "idle after it")
    res, err = c.query("INSERT INTO t(id) VALUES (10); INSERT INTO t(id) VALUES (11)")
    check(err is None and [r[2] for r in res] == ["INSERT 0 1", "INSERT 0 1"], "two statements: %s" % res)

    # Explicit transactions: T, then E after an error, ROLLBACK ends it.
    c.query("BEGIN")
    check(c.txn == "T", "in a transaction")
    res, err = c.query("SELECT nope FROM t")
    check(err is not None and err.code == "42703" and c.txn == "E", "a failed transaction: %s %s" % (err and err.fields, c.txn))
    res, err = c.query("SELECT 1")
    check(err is not None and err.code == "25P02", "commands refused in it")
    res, err = c.query("COMMIT")
    check(res[0][2] == "ROLLBACK" and c.txn == "I", "COMMIT of a failed one rolls back: %s" % res)

    res, err = c.query("")
    check(res == [(None, [], "EMPTY")], "an empty query")
    res, err = c.query("SET lock_timeout = '250ms'; SHOW lock_timeout")
    check(rows_of(res) == [["250ms"]], "SET and SHOW")
    res, err = c.query("SET application_name = 'renamed'")
    check(c.status.get("application_name") == "renamed", "a reported parameter's ParameterStatus after SET")
    res, err = c.query("SET DateStyle = 'German'")
    check(err is not None and err.code == "22023", "an unsupported DateStyle refused")
    c.terminate()


def session_messages(port):
    """docs/sql-session-messages-design.md: positions (S1)."""
    c = Client(port)
    c.query("CREATE TABLE sm(id int, s text)")
    # P: 1-based characters of the Query's text, a later statement's offset in it.
    for sql, pos in [("SELECT nope FROM sm", "8"), ("SELECT id, sm.zz FROM sm", "12"), ("SELECT 1 FROM nothere", "15"),
                     ("SELECT 1 + 'a'::text", "10"), ("SELEC 1", "1"), ("SELECT 1; SELECT 'é', missing", "23"),
                     ("SELECT", "7")]:
        res, err = c.query(sql)
        check(err is not None and err.fields.get("P") == pos, "%s: P %s: %s" % (sql, pos, err and err.fields))
    res, err = c.query("SELECT 1/0")
    check(err is not None and "P" not in err.fields, "an execution error has no position: %s" % (err and err.fields))
    # A Parse's error: its text's.
    c.parse("SELECT id, bad FROM sm")
    res, err = c.sync()
    check(err is not None and err.fields.get("P") == "12", "Parse's P: %s" % (err and err.fields))
    # Notices (S2): NoticeResponse before the CommandComplete; client_min_messages.
    res, err = c.query("DROP TABLE IF EXISTS gone1, gone2")
    check([(n.get("S"), n.get("C"), n.get("M")) for n in c.notices] ==
          [("NOTICE", "00000", 'table "gone1" does not exist, skipping'), ("NOTICE", "00000", 'table "gone2" does not exist, skipping')],
          "DROP IF EXISTS's notices: %s" % c.notices)
    res, err = c.query("CREATE VIEW smv1 AS SELECT * FROM sm; CREATE VIEW smv2 AS SELECT * FROM sm; DROP TABLE sm CASCADE")
    check(len(c.notices) == 1 and c.notices[0].get("M") == "drop cascades to 2 other objects" and
          c.notices[0].get("D") == "drop cascades to view smv1\ndrop cascades to view smv2", "CASCADE's notice: %s" % c.notices)
    res, err = c.query("COMMIT")
    check([(n.get("S"), n.get("C")) for n in c.notices] == [("WARNING", "25P01")] and res[0][2] == "COMMIT", "COMMIT's warning: %s" % c.notices)
    c.query("SET client_min_messages = warning")
    res, err = c.query("DROP TABLE IF EXISTS gone3; COMMIT")
    check([n.get("S") for n in c.notices] == [], "notices hidden, a COMMIT in the implicit transaction warns not: %s" % c.notices)
    res, err = c.query("ROLLBACK")
    check([n.get("S") for n in c.notices] == ["WARNING"], "warnings shown: %s" % c.notices)
    c.terminate()


def extended(port):
    c = Client(port)
    # Text parameters, a statement described, binary results.
    c.parse("SELECT id, s, n, d, ts, f, b, ok, iv FROM t WHERE id = $1", "byid")
    c.describe(b"S", "byid")
    c.bind(["1"], "byid", result_formats=[1])
    c.execute()
    res, err = c.sync()
    check(err is None, "extended: %s" % (err and err.fields))
    check(res[0][2] == "PARSE" and res[1][2].startswith("PARAMS") and res[2][2] == "BIND", "Parse, Describe, Bind: %s" % [r[2] for r in res])
    check(res[1][2] == "PARAMS [23]", "the parameter's type inferred: %s" % res[1][2])
    row = res[3][1][0]
    check(struct.unpack("!i", row[0])[0] == 1, "int4 binary")
    check(row[1] == b"one", "text binary")
    check(row[2] == struct.pack("!hhhhhh", 2, 0, 0, 2, 1, 5000), "numeric binary: %r" % row[2])
    check(struct.unpack("!i", row[3])[0] == 9835, "date binary: days from 2000-01-01")
    check(struct.unpack("!q", row[4])[0] == 9835 * 86400000000 + (10 * 3600 + 11 * 60 + 12) * 1000000 + 500000, "timestamp binary")
    check(struct.unpack("!d", row[5])[0] == 0.25, "float8 binary")
    check(row[6] == b"\x01\xff", "bytea binary")
    check(row[7] == b"\x01", "bool binary")
    check(struct.unpack("!qii", row[8]) == (7200000000, 1, 0), "interval binary")

    # Binary parameters of each type, round trip through a table.
    c.query("CREATE TABLE bin(i2 smallint, i8 bigint, f4 real, n numeric(12,4), t timestamptz, s varchar(10))")
    c.parse("INSERT INTO bin VALUES ($1, $2, $3, $4, $5, $6) RETURNING i2, i8, n, s", "", [21, 20, 700, 1700, 1184, 1043])
    numeric = struct.pack("!hhhh", 3, 1, 0x4000, 4) + struct.pack("!hhh", 12, 3456, 7800)   # -123456.78
    c.bind([struct.pack("!h", -7), struct.pack("!q", 2 ** 40), struct.pack("!f", 1.5), numeric, struct.pack("!q", 86400000000), b"abc"],
           param_formats=[1])
    c.describe(b"P")
    c.execute()
    res, err = c.sync()
    check(err is None, "binary parameters: %s" % (err and err.fields))
    check(rows_of(res) == [["-7", "1099511627776", "-123456.7800", "abc"]], "binary parameters stored: %s" % rows_of(res))
    check([x[0] for x in res[2][0]] == ["i2", "i8", "n", "s"], "RETURNING described before it runs: %s" % res[2][0])

    # Infinite dates and timestamps in binary: PostgreSQL's numbers both ways;
    # a number outside the type's range refused (asyncpg writes date.min as
    # -infinity; it was read as a date 5877612 BC).
    c.parse("SELECT $1::date::text, $2::timestamp::text, $1::date, $2::timestamp", "", [1082, 1114])
    c.bind([struct.pack("!i", -2 ** 31), struct.pack("!q", 2 ** 63 - 1)], param_formats=[1], result_formats=[0, 0, 1, 1])
    c.execute()
    res, err = c.sync()
    check(err is None, "infinite binary parameters: %s" % (err and err.fields))
    row = res[2][1][0]
    check(row[:2] == [b"-infinity", b"infinity"], "infinite binary parameters: %r" % row[:2])
    check(row[2:] == [struct.pack("!i", -2 ** 31), struct.pack("!q", 2 ** 63 - 1)], "infinite binary results: %r" % row[2:])
    for oid, value in ((1082, struct.pack("!i", -2 ** 31 + 1)), (1114, struct.pack("!q", -2 ** 63 + 1))):
        c.parse("SELECT $1", "", [oid])
        c.bind([value], param_formats=[1])
        c.execute()
        res, err = c.sync()
        check(err is not None and err.fields.get("C") == "22008", "a binary %d out of range: %s" % (oid, err and err.fields))

    # Rows in pieces: a portal suspended.
    c.query("CREATE TABLE many(k int)")
    c.query("INSERT INTO many SELECT * FROM generate_series(1, 10)")
    c.parse("SELECT k FROM many ORDER BY k")
    c.bind()
    c.execute(max_rows=4)
    c.execute(max_rows=4)
    c.execute(max_rows=4)
    res, err = c.sync()
    tags = [r[2] for r in res]
    check(tags == ["PARSE", "BIND", "SUSPENDED", "SUSPENDED", "SELECT 2"] or tags == ["PARSE", "BIND", "SUSPENDED", "SUSPENDED", "SELECT 10"],
          "a portal in three pieces: %s" % tags)
    check([len(r[1]) for r in res[2:]] == [4, 4, 2], "4 + 4 + 2 rows")

    # An error skips the batch's messages to Sync; the batch's writes roll back.
    c.parse("INSERT INTO many VALUES ($1)", "ins")
    c.bind(["100"], "ins")
    c.execute()
    c.bind(["x"], "ins")
    c.execute()
    c.bind(["101"], "ins")
    c.execute()
    res, err = c.sync()
    check(err is not None and err.code == "22P02", "a bad parameter: %s" % (err and err.fields))
    check(c.txn == "I", "idle after the failed batch")
    res, err = c.query("SELECT count(*) FROM many WHERE k >= 100")
    check(rows_of(res) == [["0"]], "the failed batch rolled back: %s" % rows_of(res))

    # Named statements live across batches; Close drops one.
    c.bind(["102"], "ins")
    c.execute()
    res, err = c.sync()
    check(err is None and res[-1][2] == "INSERT 0 1", "a named statement reused: %s" % res)
    c.close_stmt("ins")
    c.bind(["103"], "ins")
    res, err = c.sync()
    check(err is not None and err.code == "26000", "a closed statement is gone")
    c.parse("SELECT 1; SELECT 2")
    res, err = c.sync()
    check(err is not None and err.code == "42601", "two commands in a Parse refused")
    c.parse("SELECT $1::int + $2::int")
    c.bind(["1"])
    res, err = c.sync()
    check(err is not None and err.code == "08P01", "too few parameters: %s" % (err and err.fields))

    # An error goes out at once: a client's Flush after a failed Parse (asyncpg's
    # prepare) gets the ErrorResponse without a Sync.
    c.parse("SELECT * FROM nope", "nope")
    c.describe(b"S", "nope")
    c.send(b"H")
    c.sock.settimeout(10)
    t, body = c.recv()
    check(t == b"E" and b"42P01" in body, "the error before Sync: %r %r" % (t, body[:60]))
    c.sock.settimeout(None)
    res, err = c.sync()
    check(err is None and c.txn == "I", "Sync after the flushed error: %s" % (err and err.fields))

    # Arrays in binary both ways (array_send, array_recv; docs/sql-pg-compat-design.md, P1).
    arr = struct.pack("!iiiii", 1, 1, 23, 3, 1) + struct.pack("!ii", 4, 7) + struct.pack("!i", -1) + struct.pack("!ii", 4, 9)
    c.parse("SELECT $1::int8[] || 10::int8, cardinality($1)", "", [1007])
    c.bind([arr], param_formats=[1], result_formats=[1])
    c.execute()
    res, err = c.sync()
    check(err is None, "a binary array parameter: %s" % (err and err.fields))
    if err is None:
        row = res[-1][1][0]
        want = struct.pack("!iiiii", 1, 1, 20, 4, 1) + b"".join(struct.pack("!iq", 8, v) for v in (7,)) + struct.pack("!i", -1) \
            + b"".join(struct.pack("!iq", 8, v) for v in (9, 10))
        check(row[0] == want, "int8[] in binary: %r" % row[0])
        check(struct.unpack("!i", row[1])[0] == 3, "cardinality of the parameter")
    c.terminate()


def locking(port):
    a, b = Client(port), Client(port)
    a.query("CREATE TABLE acc(k int PRIMARY KEY, v int)")
    a.query("INSERT INTO acc VALUES (1, 10)")
    a.query("BEGIN")
    a.query("UPDATE acc SET v = 20 WHERE k = 1")
    b.query("SET lock_timeout = '200ms'")
    t0 = time.time()
    res, err = b.query("SELECT v FROM acc")
    check(err is not None and err.code == "55P03", "another session's transaction holds the database: %s" % (err and err.fields))
    check(time.time() - t0 >= 0.18, "it waited for the lock_timeout")
    a.query("COMMIT")
    res, err = b.query("SELECT v FROM acc")
    check(rows_of(res) == [["20"]], "the commit seen after: %s" % rows_of(res))

    # A waiter canceled by CancelRequest.
    a.query("BEGIN")
    b.query("SET lock_timeout = '20s'")
    b.send(b"Q", b"SELECT v FROM acc\0")
    time.sleep(0.3)
    cancel = socket.create_connection(("127.0.0.1", port))
    cancel.sendall(struct.pack("!iiii", 16, 80877102, b.pid, b.key))
    cancel.close()
    res, err = b.results()
    check(err is not None and err.code == "57014", "a waiter canceled: %s" % (err and err.fields))

    # A connection that ends in a transaction: rolled back, the lock free.
    a.query("UPDATE acc SET v = 30 WHERE k = 1")
    a.sock.close()
    time.sleep(0.2)
    res, err = b.query("SELECT v FROM acc")
    check(err is None and rows_of(res) == [["20"]], "a dropped connection's transaction rolled back: %s %s" % (rows_of(res) if res else res, err and err.fields))
    b.terminate()


def scram_and_tls(passwords, cert, key):
    s = Server("--passwords", passwords, "--tls-cert", cert, "--tls-key", key)
    try:
        c = Client(s.port, user="alice", password="pencil")
        res, err = c.query("SELECT 'in' AS x")
        check(rows_of(res) == [["in"]], "SCRAM-SHA-256 with the right password")
        c.terminate()
        for user, pw in (("alice", "wrong"), ("nobody", "pencil")):
            try:
                Client(s.port, user=user, password=pw)
                check(False, "a wrong password refused (%s)" % user)
            except PgError as e:
                check(e.code == "28P01" and e.fields.get("S") == "FATAL", "28P01 for %s: %s" % (user, e.fields))
        c = Client(s.port, user="alice", password="pencil", tls=True)
        res, err = c.query("SELECT 'over TLS' AS x")
        check(rows_of(res) == [["over TLS"]], "a query over TLS")
        c.terminate()
    finally:
        s.stop()


def main():
    db = os.path.join(WORK, "test.mdb")
    for f in (db, db + ".tmp"):
        if os.path.exists(f):
            os.remove(f)
    s = Server("--db", db)
    try:
        simple_and_text(s.port)
        session_messages(s.port)
        extended(s.port)
        locking(s.port)
        # A Startup with a protocol option: NegotiateProtocolVersion.
        sock = socket.create_connection(("127.0.0.1", s.port))
        body = struct.pack("!i", 196610) + b"user\0x\0_pq_.foo\0bar\0\0"
        sock.sendall(struct.pack("!i", len(body) + 4) + body)
        data = sock.recv(4096)
        check(data[:1] == b"v" and struct.unpack("!ii", data[5:13]) == (0, 1) and b"_pq_.foo" in data, "NegotiateProtocolVersion: %r" % data[:40])
        sock.close()
    finally:
        s.stop()

    # The file kept: a new server reads it.
    s = Server("--db", db)
    try:
        c = Client(s.port)
        res, err = c.query("SELECT v FROM acc")
        check(rows_of(res) == [["20"]], "the database read back from its file: %s %s" % (res, err and err.fields))
        c.terminate()
    finally:
        s.stop()

    # SCRAM and TLS: a password file and a self-signed certificate.
    verifier = subprocess.run([MSQLD, "--make-verifier"], input="pencil\n", capture_output=True, text=True).stdout.strip()
    passwords = os.path.join(WORK, "passwords")
    with open(passwords, "w") as f:
        f.write("# test\nalice:%s\n" % verifier)
    cert, key = os.path.join(WORK, "cert.pem"), os.path.join(WORK, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-subj", "/CN=localhost",
                    "-days", "2", "-keyout", key, "-out", cert], check=True, capture_output=True)
    scram_and_tls(passwords, cert, key)

    if failures:
        sys.stderr.write("%d failed\n" % len(failures))
        sys.exit(1)
    print("ok")


main()
