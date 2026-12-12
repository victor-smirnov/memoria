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
import shutil
import struct
import subprocess
import sys
import threading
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
        self.notifications = []   # NotificationResponses: (pid, channel, payload)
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
    def notification(b):
        pid = struct.unpack("!i", b[:4])[0]
        ch, pl, _ = b[4:].split(b"\0")
        return (pid, ch.decode(), pl.decode())

    # NotificationResponses an idle session receives without asking, within `timeout` s.
    def wait_notifications(self, timeout=2.0):
        self.sock.settimeout(timeout)
        try:
            while True:
                t, b = self.recv()
                if t == b"A":
                    self.notifications.append(self.notification(b))
                if not self.buf:
                    self.sock.settimeout(0.2)
        except (socket.timeout, TimeoutError):
            pass
        finally:
            self.sock.settimeout(20)
        return self.notifications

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
        self.copy = []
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
            elif t in (b"H", b"G"):
                # COPY's response: the format, the columns and their formats.
                fmt, n = struct.unpack("!bh", b[:3])
                self.copy.append(("OUT" if t == b"H" else "IN", fmt, list(struct.unpack("!%dh" % n, b[3:]))))
                if t == b"G":
                    # COPY FROM STDIN: the messages the test gave (CopyData,
                    # CopyDone or CopyFail, maybe a Sync).
                    for mt, mb in getattr(self, "copy_send", []):
                        self.send(mt, mb)
            elif t == b"d":
                self.copy.append(b)
            elif t == b"c":
                self.copy.append("DONE")
            elif t == b"E":
                err = PgError(self.fields(b))
            elif t == b"N":
                self.notices.append(self.fields(b))
            elif t == b"A":
                self.notifications.append(self.notification(b))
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

    # Review Q-R5: a statement not parsed aborts a transaction too (Query and
    # Parse); SAVEPOINT in a Query's implicit transaction is 25P01.
    c.query("BEGIN")
    c.query("INSERT INTO t(id) VALUES (20)")
    res, err = c.query("selec 1")
    check(err is not None and err.code == "42601" and c.txn == "E", "a syntax error aborts: %s %s" % (err and err.fields, c.txn))
    res, err = c.query("COMMIT")
    check(res[0][2] == "ROLLBACK", "its COMMIT rolls back: %s" % res)
    c.query("BEGIN")
    c.query("INSERT INTO t(id) VALUES (21)")
    c.parse("selec 2")
    res, err = c.sync()
    check(err is not None and c.txn == "E", "a Parse's syntax error aborts: %s %s" % (err and err.fields, c.txn))
    c.query("ROLLBACK")
    res, err = c.query("INSERT INTO t(id) VALUES (22); SAVEPOINT a; INSERT INTO t(id) VALUES (23)")
    check(err is not None and err.code == "25P01", "SAVEPOINT in an implicit transaction: %s" % (err and err.fields))
    res, err = c.query("SELECT count(*) FROM t WHERE id >= 20")
    check(rows_of(res) == [["0"]] and c.txn == "I", "nothing kept: %s %s" % (rows_of(res), c.txn))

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

    # M-R18 (docs/memoria-review.md): an array's element type read from the
    # wire was not checked: an int4[] whose elements are int4[] recursed
    # once per level, and 100k levels overflowed the session fiber's stack
    # (the server went down).
    depth = 100000
    inner = struct.pack("!iii", 0, 0, 23)
    parts, size = [], len(inner)
    for _ in range(depth):
        parts.append(struct.pack("!iiiiii", 1, 0, 1007, 1, 1, size))
        size += 24
    nested = b"".join(reversed(parts)) + inner
    c.parse("SELECT cardinality($1)", "", [1007])
    c.bind([nested], param_formats=[1])
    c.execute()
    res, err = c.sync()
    check(err is not None, "an array of arrays in binary is refused")
    res, err = c.query("SELECT 1")
    check(err is None, "the server still answers")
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


def review_q9(port):
    """docs/sql-ctr-review.md, Q-R9: a misbehaving client."""
    a, b = Client(port), Client(port)
    # Deep nesting: 54001, the server and the session live.
    for q in ["select " + "(" * 1000 + "1" + ")" * 1000, "select " + "not " * 50000 + "true",
              "select " + "1+" * 20000 + "1", "select " + "array[" * 3000 + "1" + "]" * 3000]:
        res, err = a.query(q)
        check(err is not None and err.code == "54001", "deep nesting refused: %s" % (err and err.fields))
    res, err = a.query("select 1")
    check(rows_of(res) == [["1"]], "the session lives after it")
    # Another session's failed SET/SHOW does not abort a transaction.
    a.query("CREATE TABLE q9(k int)")
    a.query("BEGIN")
    a.query("INSERT INTO q9 VALUES (1)")
    res, err = b.query("SHOW nosuch")
    check(err is not None and err.code == "42704", "SHOW of no parameter: %s" % (err and err.fields))
    res, err = a.query("INSERT INTO q9 VALUES (2)")
    check(err is None and a.txn == "T", "the other transaction goes on: %s %s" % (err and err.fields, a.txn))
    res, err = b.query("SET transaction_read_only = on")
    a.query("COMMIT")
    res, err = b.query("SHOW transaction_read_only")
    check(rows_of(res) == [["off"]], "a transaction's mode outside one has no effect: %s" % rows_of(res))
    a.query("INSERT INTO q9 SELECT g FROM generate_series(3, 10) g")
    # Two portals of one statement: each its own run.
    a.query("BEGIN")
    a.parse("select k from q9 where k > $1 order by k", name="s9")
    a.bind(["0"], name="s9", portal="p1")
    a.execute("p1", 2)
    a.bind(["7"], name="s9", portal="p2")
    a.execute("p2", 1)
    a.execute("p1", 2)
    res, err = a.sync()
    got = [r[1] for r in res if r[1]]
    check(err is None and got == [[[b"1"], [b"2"]], [[b"8"]], [[b"3"], [b"4"]]], "two portals of a statement: %s %s" % (got, err and err.fields))
    # A portal ends with its transaction's COMMIT in the batch.
    a.bind(["0"], name="s9", portal="p3")
    a.execute("p3", 1)
    a.parse("commit")
    a.bind()
    a.execute()
    a.execute("p3", 1)
    res, err = a.sync()
    check(err is not None and err.code == "34000", "a portal after COMMIT: %s" % (err and err.fields))
    # More parameters than the statement has; NUL and invalid UTF-8 in text.
    a.parse("select $1::int")
    a.bind(["5", "6"])
    a.execute()
    res, err = a.sync()
    check(err is not None and err.code == "08P01", "a Bind of too many parameters: %s" % (err and err.fields))
    a.parse("select $1::text")
    a.bind([b"1\0CXXXXX\0Mspoofed\0"])
    a.execute()
    res, err = a.sync()
    check(err is not None and err.code == "22021", "a NUL in a text parameter: %s" % (err and err.fields))
    a.send(b"Q", b"select '\xff\xfe'\0")
    res, err = a.results()
    check(err is not None and err.code == "22021", "invalid UTF-8 in a query: %s" % (err and err.fields))
    a.send(b"Q", b"select 1\0select 2\0")
    res, err = a.results()
    check(err is not None and err.code == "08P01" and a.txn == "I", "a NUL in a Query is an error: %s" % (err and err.fields))
    res, err = a.query("select 2")
    check(rows_of(res) == [["2"]], "the session lives after it")
    # A message of an unknown type: refused from its type byte, its body not waited for.
    c = Client(port)
    c.sock.sendall(b"Z" + struct.pack("!i", 1 << 30))
    t, body = c.recv()
    check(t == b"E" and b"08P01" in body, "an unknown message type refused at once: %r" % body[:60])
    a.terminate()
    b.terminate()


def review_q16(port):
    """docs/sql-ctr-review.md, Q-R16: concurrent sessions."""
    a, b, c = Client(port), Client(port), Client(port)
    a.query("CREATE TABLE q16(k int PRIMARY KEY, v int, w text)")
    a.query("INSERT INTO q16 VALUES (1, 1, 'a')")
    # A pipelined batch of one client does not stall the others.
    n = 20000
    a.sock.sendall(b"".join(b"Q" + struct.pack("!i", 4 + len(q) + 1) + q + b"\0"
                            for q in [b"SELECT 1"] * n))
    time.sleep(0.05)
    t0 = time.time()
    res, err = c.query("SHOW lock_timeout")
    stalled = time.time() - t0
    for _ in range(n):
        a.results()
    check(err is None and stalled < 0.5, "a session served during another's pipelined batch: %.2fs" % stalled)
    # A fractional lock_timeout, PostgreSQL's units.
    a.query("BEGIN")
    a.query("UPDATE q16 SET v = 2 WHERE k = 1")
    for text, lo, hi in [("0.3s", 0.25, 2.0), ("1500us", 0.0, 1.0)]:
        b.query("SET lock_timeout = '%s'" % text)
        t0 = time.time()
        res, err = b.query("SELECT v FROM q16")
        took = time.time() - t0
        check(err is not None and err.code == "55P03" and lo <= took < hi, "lock_timeout '%s': %.2fs %s" % (text, took, err and err.fields))
    a.query("ROLLBACK")
    # A prepared statement whose columns change: 0A000, not rows of the new shape.
    for kind in ("sql", "protocol"):
        a.query("DROP TABLE IF EXISTS q16p")
        a.query("CREATE TABLE q16p(k int PRIMARY KEY, v int, w text)")
        a.query("INSERT INTO q16p VALUES (1, 1, 'a')")
        if kind == "sql":
            a.query("PREPARE p16 AS SELECT * FROM q16p WHERE k = $1")
            res, err = a.query("EXECUTE p16(1)")
            check(err is None and rows_of(res) == [["1", "1", "a"]], "EXECUTE before: %s" % (err and err.fields))
            b.query("ALTER TABLE q16p DROP COLUMN v")
            res, err = a.query("EXECUTE p16(1)")
            a.query("DEALLOCATE p16")
        else:
            a.parse("SELECT * FROM q16p WHERE k = $1", name="s16")
            a.bind(["1"], name="s16")
            a.execute()
            res, err = a.sync()
            b.query("ALTER TABLE q16p DROP COLUMN v")
            a.bind(["1"], name="s16")
            a.execute()
            res, err = a.sync()
            a.close_stmt("s16")
            a.sync()
        check(err is not None and err.code == "0A000", "%s: cached plan must not change result type: %s" % (kind, err and err.fields))
    b.query("SET lock_timeout = '30s'")
    a.terminate(); b.terminate(); c.terminate()


def review_q19(port):
    """Q-R19: what drivers read of a statement's description and errors."""
    a, b = Client(port), Client(port)
    # RowDescription's typmods: a time's precision, an array's element's.
    a.send(b"Q", b"SELECT '2020-01-01'::timestamp(3) AS x, ARRAY['a']::varchar(5)[] AS y, 1.5::numeric(10,2) AS z\0")
    mods = None
    while True:
        t, body = a.recv()
        if t == b"T":
            n = struct.unpack("!h", body[:2])[0]
            at, mods = 2, []
            for _ in range(n):
                z = body.index(b"\0", at)
                mods.append(struct.unpack("!ihihih", body[z + 1:z + 19])[4])
                at = z + 19
        if t == b"Z":
            break
    check(mods == [3, 9, (10 << 16 | 2) + 4], "RowDescription's typmods: %s" % mods)
    # A cached statement whose result changes: 0A000 with PostgreSQL's
    # routine, which the drivers re-prepare on.
    a.query("CREATE TABLE q19r(x int, y text, z int)")
    a.parse("SELECT * FROM q19r", name="s19")
    a.bind(name="s19")
    a.execute()
    a.sync()
    b.query("ALTER TABLE q19r DROP COLUMN y")
    a.bind(name="s19")
    a.execute()
    res, err = a.sync()
    check(err is not None and err.code == "0A000" and err.fields.get("R") == "RevalidateCachedQuery",
          "a re-prepare asked for: %s" % (err and err.fields))
    a.terminate(); b.terminate()


def temp_tables(port):
    """docs/sql-temp-tables-design.md: a session's temporary relations are its
    own, searched first, and dropped at its end."""
    a, b = Client(port), Client(port)
    a.query("CREATE TABLE tt(v text)")
    a.query("INSERT INTO tt VALUES ('public')")
    a.query("CREATE TEMP TABLE tt(v text)")
    a.query("INSERT INTO tt VALUES ('a')")
    b.query("CREATE TEMP TABLE tt(v text)")
    b.query("INSERT INTO tt VALUES ('b')")
    for who, c, want in (("a", a, "a"), ("b", b, "b")):
        res, err = c.query("SELECT v FROM tt")
        check(rows_of(res) == [[want]], "session %s reads its own temporary table: %s %s" % (who, rows_of(res), err and err.fields))
    res, err = a.query("SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()")
    a_schema = rows_of(res)[0][0]
    res, err = b.query("SELECT v FROM %s.tt" % a_schema)
    check(err is not None and err.code == "0A000", "another session's temporary table not read: %s" % (err and err.fields))
    res, err = b.query("SELECT pg_is_other_temp_schema(oid), pg_is_other_temp_schema(pg_my_temp_schema()) FROM pg_namespace WHERE nspname = '%s'" % a_schema)
    check(rows_of(res) == [["t", "f"]], "pg_is_other_temp_schema: %s %s" % (rows_of(res), err and err.fields))
    res, err = b.query("SELECT count(*) FROM pg_class c WHERE relname = 'tt' AND pg_table_is_visible(c.oid)")
    check(rows_of(res) == [["1"]], "one tt visible: %s" % rows_of(res))
    res, err = b.query("CREATE TABLE %s.x(a int)" % a_schema)
    check(err is not None and err.code == "42P16", "no relation made in another session's temporary schema: %s" % (err and err.fields))
    # ON COMMIT DELETE ROWS in a session, a commit of another's not touching it.
    a.query("CREATE TEMP TABLE td(k int) ON COMMIT DELETE ROWS")
    a.query("BEGIN")
    a.query("INSERT INTO td VALUES (1)")
    res, err = a.query("SELECT count(*) FROM td")
    check(rows_of(res) == [["1"]], "rows until the commit: %s" % rows_of(res))
    a.query("COMMIT")
    res, err = a.query("SELECT count(*) FROM td")
    check(rows_of(res) == [["0"]], "none after: %s" % rows_of(res))
    # A session's end drops them; the other's stay.
    a.terminate()
    time.sleep(0.2)
    res, err = b.query("SELECT count(*) FROM pg_namespace WHERE nspname = '%s'" % a_schema)
    check(rows_of(res) == [["0"]], "an ended session's temporary schema dropped: %s" % rows_of(res))
    res, err = b.query("SELECT v FROM tt")
    check(rows_of(res) == [["b"]], "the other's temporary table stays: %s" % rows_of(res))
    # A session ending in a transaction: rolled back, then its relations dropped.
    c = Client(port)
    c.query("CREATE TEMP TABLE tc(a int)")
    c.query("BEGIN")
    c.query("INSERT INTO tc VALUES (1)")
    res, err = c.query("SELECT nspname FROM pg_namespace WHERE oid = pg_my_temp_schema()")
    c_schema = rows_of(res)[0][0]
    c.terminate()
    time.sleep(0.2)
    res, err = b.query("SELECT count(*) FROM pg_class c JOIN pg_namespace n ON n.oid = c.relnamespace WHERE nspname = '%s'" % c_schema)
    check(rows_of(res) == [["0"]], "a session ended in a transaction: its relations dropped: %s" % rows_of(res))
    b.query("DROP TABLE tt")
    res, err = b.query("SELECT v FROM tt")
    check(rows_of(res) == [["public"]], "the public table seen again: %s" % rows_of(res))
    b.query("DROP TABLE tt")
    b.terminate()


def copy(port):
    # COPY TO STDOUT (docs/sql-copy-design.md, C1): CopyOutResponse, CopyData,
    # CopyDone, CommandComplete; a stream larger than the 64 KiB buffer.
    c = Client(port)
    c.copy = []
    res, err = c.query("CREATE TABLE cp(a int, b text); "
                       "INSERT INTO cp SELECT g, repeat('x', 50) FROM generate_series(1, 5000) g")
    check(err is None, "copy setup: %s" % (err and err.fields))
    res, err = c.query("COPY cp TO STDOUT")
    check(err is None, "COPY TO STDOUT: %s" % (err and err.fields))
    check(c.copy[0] == ("OUT", 0, [0, 0]), "CopyOutResponse: %r" % (c.copy[:1],))
    check(c.copy[-1] == "DONE", "CopyDone at the end")
    data = b"".join(x for x in c.copy[1:-1])
    lines = data.decode().splitlines()
    check(len(lines) == 5000 and lines[0] == "1\t" + "x" * 50 and len(data) > 65536, "COPY TO's data: %d lines" % len(lines))
    check(res[-1][2] == "COPY 5000", "COPY's tag: %r" % (res[-1][2],))
    res, err = c.query("COPY (SELECT a FROM cp WHERE a <= 2) TO STDOUT (FORMAT json)")
    check(c.copy == [("OUT", 0, [0]), b'{"a":1}\n', b'{"a":2}\n', "DONE"] or
          (c.copy[0] == ("OUT", 0, [0]) and b"".join(c.copy[1:-1]) == b'{"a":1}\n{"a":2}\n'), "json's one column: %r" % (c.copy,))
    # The extended protocol's COPY.
    c.copy = []
    c.parse("COPY (SELECT a FROM cp WHERE a <= 3) TO STDOUT (FORMAT csv)")
    c.bind()
    c.execute()
    res, err = c.sync()
    check(err is None and c.copy[0] == ("OUT", 0, [0]) and b"".join(c.copy[1:-1]) == b"1\n2\n3\n" and c.copy[-1] == "DONE"
          and res[-1][2] == "COPY 3", "extended COPY TO: %r %r %s" % (c.copy, res, err and err.fields))
    # COPY FROM STDIN (C2): CopyInResponse, the data in chunks that cut lines.
    c.query("CREATE TABLE ci(a int, b text)")
    c.copy_send = [(b"d", b"1\tone\n2\t"), (b"d", b"two\n3"), (b"d", b"\tthree\n"), (b"c", b"")]
    res, err = c.query("COPY ci FROM STDIN")
    check(err is None and c.copy == [("IN", 0, [0, 0])] and res[-1][2] == "COPY 3", "COPY FROM STDIN: %r %r %s" % (c.copy, res, err and err.fields))
    res, err = c.query("SELECT a, b FROM ci ORDER BY a")
    check(rows_of(res) == [["1", "one"], ["2", "two"], ["3", "three"]], "COPY FROM's rows: %s" % rows_of(res))
    # CopyFail: 57014 with the client's message; the rows not kept.
    c.copy_send = [(b"d", b"4\tfour\n"), (b"f", b"client gave up\0")]
    res, err = c.query("COPY ci FROM STDIN")
    check(err is not None and err.fields.get("C") == "57014" and err.fields.get("M") == "COPY from stdin failed: client gave up",
          "CopyFail: %s" % (err and err.fields))
    # A bad value: the error and its CONTEXT; the rest of the data dropped.
    c.copy_send = [(b"d", b"5\tfive\nx\tbad\n"), (b"d", b"7\tseven\n"), (b"c", b"")]
    res, err = c.query("COPY ci FROM STDIN")
    check(err is not None and err.fields.get("C") == "22P02" and err.fields.get("W") == 'COPY ci, line 2, column a: "x"',
          "a bad value's CONTEXT: %s" % (err and err.fields))
    # Another message inside a COPY: 08P01, then FATAL (Q-R21; review_q21).
    res, err = c.query("SELECT count(*) FROM ci")
    check(err is None and rows_of(res) == [["3"]], "the failed COPYs kept nothing: %s %s" % (rows_of(res), err))
    # The extended protocol's: the batch's Sync ignored inside the COPY, another after it.
    c.copy_send = [(b"d", b"8,eight\n"), (b"c", b""), (b"S", b"")]
    c.copy = []
    c.parse("COPY ci FROM STDIN (FORMAT csv)")
    c.bind()
    c.execute()
    res, err = c.sync()
    check(err is None and c.copy == [("IN", 0, [0, 0])] and any(r[2] == "COPY 1" for r in res),
          "extended COPY FROM: %r %r %s" % (c.copy, res, err and err.fields))
    c.copy_send = []
    res, err = c.query("SELECT b FROM ci WHERE a = 8")
    check(rows_of(res) == [["eight"]], "extended COPY FROM's row: %s" % rows_of(res))
    # FORMAT binary (C3): the responses' format codes; COPY TO's stream into
    # COPY FROM in chunks of 3 bytes (fields cut anywhere); a cut stream's error.
    c.copy, c.copy_send = [], []
    res, err = c.query("COPY (SELECT a, b FROM ci ORDER BY a) TO STDOUT (FORMAT binary)")
    data = b"".join(x for x in c.copy[1:-1])
    check(err is None and c.copy[0] == ("OUT", 1, [1, 1]) and data.startswith(b"PGCOPY\n\xff\r\n\x00") and data.endswith(b"\xff\xff")
          and res[-1][2] == "COPY 4", "COPY TO binary: %r %s" % (c.copy[:1], err and err.fields))
    c.query("CREATE TABLE cib(a int, b text)")
    c.copy_send = [(b"d", data[i:i + 3]) for i in range(0, len(data), 3)] + [(b"c", b"")]
    res, err = c.query("COPY cib FROM STDIN (FORMAT binary)")
    check(err is None and c.copy == [("IN", 1, [1, 1])] and res[-1][2] == "COPY 4", "COPY FROM binary: %r %r %s" % (c.copy, res, err and err.fields))
    res, err = c.query("SELECT count(*) FROM cib JOIN ci USING (a) WHERE cib.b IS NOT DISTINCT FROM ci.b")
    check(rows_of(res) == [["4"]], "the binary round trip's rows: %s" % rows_of(res))
    c.copy_send = [(b"d", data[:30]), (b"c", b"")]
    res, err = c.query("COPY cib FROM STDIN (FORMAT binary)")
    check(err is not None and err.fields.get("C") == "22P04" and err.fields.get("M") == "unexpected EOF in COPY data"
          and err.fields.get("W", "").startswith("COPY cib, line 1, column "), "a cut binary stream: %s" % (err and err.fields))
    c.copy_send = []
    # The server's files and programs: refused (no roles; PostgreSQL's 42501).
    for sql, what in (("COPY cp TO '/tmp/x'", "COPY to a file"), ("COPY cp FROM '/tmp/x'", "COPY from a file"),
                      ("COPY cp TO PROGRAM 'cat'", "COPY to or from an external program")):
        res, err = c.query(sql)
        check(err is not None and err.fields.get("C") == "42501" and what in err.fields.get("M", ""), "%s: %s" % (sql, err and err.fields))
    c.terminate()


def review_q21(port):
    """Q-R21 (docs/sql-ctr-review.md): COPY in msqld."""
    # A COPY waiting on its client: another session's statement waits for the
    # database, never 54001 (its stack was measured from the COPY's anchor,
    # another fiber's stack).
    for k in range(3):
        a, b = Client(port), Client(port)
        a.query("CREATE TABLE IF NOT EXISTS q21w (x int)")
        a.send(b"Q", b"COPY q21w FROM STDIN\0")
        t, _ = a.recv()
        check(t == b"G", "CopyInResponse: %r" % t)
        b.query("SET lock_timeout = 300")
        res, err = b.query("SELECT 1")
        check(err is not None and err.fields.get("C") == "55P03", "a statement beside a waiting COPY waits (%d): %s" % (k, err and err.fields))
        a.send(b"d", b"1\n")
        a.send(b"c")
        res, err = a.results()
        check(err is None and res[-1][2] == "COPY 1", "the COPY goes on: %r %s" % (res, err and err.fields))
        a.terminate()
        b.terminate()
    # Another message inside a COPY FROM STDIN: CopyGetData's ERROR, then the
    # FATAL of a protocol out of sync; the connection ends, nothing loaded.
    c = Client(port)
    c.send(b"Q", b"COPY q21w FROM STDIN\0")
    t, _ = c.recv()
    c.send(b"d", b"2\n")
    c.send(b"Q", b"SELECT 1\0")
    msgs = []
    try:
        while True:
            msgs.append(c.recv())
    except EOFError:
        pass
    sev = [(Client.fields(b).get("S"), Client.fields(b).get("C"), Client.fields(b).get("M")) for t, b in msgs if t == b"E"]
    check(sev == [("ERROR", "08P01", "unexpected message type 0x51 during COPY from stdin"),
                  ("FATAL", "08P01", "terminating connection because protocol synchronization was lost")]
          and all(t != b"Z" for t, _ in msgs), "a query inside COPY: %r" % (msgs,))
    c = Client(port)
    res, err = c.query("SELECT count(*) FROM q21w")
    check(rows_of(res) == [["3"]], "the broken COPY loaded nothing: %s %s" % (rows_of(res), err))
    # A prepared COPY TO after ALTER TABLE: the columns now, in its
    # CopyOutResponse and its rows (they were those of its Parse).
    c.query("CREATE TABLE q21d (a int, b text)")
    c.query("INSERT INTO q21d VALUES (1, 'x')")
    c.parse("COPY q21d TO STDOUT", name="q21so")
    c.sync()
    c.query("ALTER TABLE q21d ADD COLUMN c int DEFAULT 7")
    c.copy = []
    c.bind(name="q21so")
    c.execute()
    res, err = c.sync()
    check(err is None and c.copy == [("OUT", 0, [0, 0, 0]), b"1\tx\t7\n", "DONE"], "COPY TO after ADD COLUMN: %r %s" % (c.copy, err and err.fields))
    c.query("ALTER TABLE q21d DROP COLUMN b")
    c.copy = []
    c.bind(name="q21so")
    c.execute()
    res, err = c.sync()
    check(err is None and c.copy == [("OUT", 0, [0, 0]), b"1\t7\n", "DONE"], "COPY TO after DROP COLUMN: %r %s" % (c.copy, err and err.fields))
    # A binary parameter's bytes: too many are the parameter's error, too few
    # the message's (exec_bind_message, pq_getmsgint).
    for v, state, msg in ((b"\0\0\0\0\7", "22P03", "incorrect binary data format in bind parameter 1"),
                          (b"\0\7", "08P01", "insufficient data left in message")):
        c.parse("SELECT $1::int4", types=(23,))
        c.bind(params=(v,), param_formats=(1,))
        c.execute()
        res, err = c.sync()
        check(err is not None and (err.fields.get("C"), err.fields.get("M")) == (state, msg), "a binary int4 of %d bytes: %s" % (len(v), err and err.fields))
    c.terminate()


def review_q26(port):
    """Q-R26 (docs/sql-ctr-review.md): sessions, notifications, settings."""
    # A listener that does not read: the notifier goes on (its notifications
    # wait in the listener's queue), others' statements do not wait, and the
    # listener's close while its notifications are written does not abort msqld.
    L, S, C = Client(port), Client(port), Client(port)
    L.sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
    L.query("LISTEN q26big")
    done = [0, None]
    def sender():
        try:
            for i in range(600):
                r, e = S.query("NOTIFY q26big, '" + "x" * 7990 + "'")
                if e:
                    done[1] = e.fields
                    return
                done[0] = i + 1
        except Exception as ex:
            done[1] = repr(ex)
    th = threading.Thread(target=sender, daemon=True)
    th.start()
    th.join(30)
    check(done == [600, None], "a notifier beside a listener that does not read: %r" % (done,))
    t0 = time.time()
    res, err = C.query("SELECT 1")
    check(err is None and time.time() - t0 < 1, "another session beside it: %s" % (err and err.fields))
    S.query("NOTIFY q26big, 'last'")
    L.sock.close()
    time.sleep(0.5)
    res, err = C.query("SELECT 1")
    check(err is None and rows_of(res) == [["1"]], "the server after the listener closed: %s" % (err and err.fields))
    S.terminate()

    # NOTIFY in an extended batch: its implicit transaction's, none when it
    # fails; a Query's duplicates folded.
    L, S = Client(port), Client(port)
    L.query("LISTEN q26")
    S.parse("NOTIFY q26, 'e1'")
    S.bind()
    S.execute()
    S.parse("SELECT 1/0")
    S.bind()
    S.execute()
    res, err = S.sync()
    check(err is not None and err.code == "22012", "the failing batch: %s" % (err and err.fields))
    S.query("NOTIFY q26, 'd'; NOTIFY q26, 'd'")
    got = [n[2] for n in L.wait_notifications(1.0)]
    check(got == ["d"], "a failing batch's NOTIFY dropped, a Query's duplicates folded: %r" % got)

    # pg_stat_activity: the client's text, not the implicit COMMIT.
    S.query("SELECT 1; SELECT 2")
    res, err = C.query("SELECT query FROM pg_stat_activity WHERE pid = %d" % S.pid)
    check(rows_of(res) == [["SELECT 1; SELECT 2"]], "a Query's text in pg_stat_activity: %s" % rows_of(res))
    S.parse("SELECT $1::int", types=(23,))
    S.bind(params=(b"5",))
    S.execute()
    S.sync()
    res, err = C.query("SELECT query FROM pg_stat_activity WHERE pid = %d" % S.pid)
    check(rows_of(res) == [["SELECT $1::int"]], "an Execute's text in pg_stat_activity: %s" % rows_of(res))

    # A session waiting for the database: active, its query, wait_event Lock;
    # statement_timeout ends the wait.
    C.query("CREATE TABLE q26w (a int)")
    C.query("BEGIN")
    C.query("INSERT INTO q26w VALUES (1)")
    S.query("SET lock_timeout = '5s'")
    S.send(b"Q", b"SELECT count(*) FROM q26w\0")
    time.sleep(0.3)
    res, err = C.query("SELECT state, query, wait_event_type FROM pg_stat_activity WHERE pid = %d" % S.pid)
    check(rows_of(res) == [["active", "SELECT count(*) FROM q26w", "Lock"]], "a waiting session's activity: %s" % rows_of(res))
    C.query("COMMIT")
    res, err = S.results()
    check(err is None and rows_of(res) == [["1"]], "the waiter runs after: %s" % (err and err.fields))
    res, err = L.query("SELECT state, wait_event_type FROM pg_stat_activity WHERE pid = %d" % S.pid)
    check(rows_of(res) == [["idle", None]], "after the wait: %s" % rows_of(res))
    C.query("BEGIN")
    C.query("INSERT INTO q26w VALUES (2)")
    S.query("SET statement_timeout = 200")
    t0 = time.time()
    res, err = S.query("SELECT count(*) FROM q26w")
    check(err is not None and (err.code, err.fields.get("M")) == ("57014", "canceling statement due to statement timeout") and time.time() - t0 < 2,
          "statement_timeout while waiting: %s" % (err and err.fields))
    C.query("ROLLBACK")
    S.query("RESET statement_timeout")
    L.terminate()
    S.terminate()

    # RESET, SET TO DEFAULT, RESET ALL, DISCARD ALL: the startup's values.
    a = Client(port, params={"application_name": "first", "options": "-c search_path=foo"})
    for sql in ("SET application_name = 'x'", "RESET application_name"):
        a.query(sql)
    res, err = a.query("SHOW application_name")
    check(rows_of(res) == [["first"]], "RESET: the startup's value: %s" % rows_of(res))
    a.query("SET application_name = 'x'")
    a.query("SET search_path = public")
    a.query("RESET ALL")
    res, err = a.query("SELECT current_setting('application_name'), current_setting('search_path')")
    check(rows_of(res) == [["first", "foo"]], "RESET ALL: the startup's values: %s" % rows_of(res))
    a.query("SET application_name = 'y'")
    a.parse("SELECT 7", name="q26s")
    a.sync()
    res, err = a.query("DISCARD ALL")
    check(a.status.get("application_name") == "first", "DISCARD ALL's ParameterStatus: %r" % a.status)
    res, err = a.query("SHOW application_name")
    check(rows_of(res) == [["first"]], "DISCARD ALL resets the settings: %s" % rows_of(res))
    a.bind(name="q26s")
    a.execute()
    res, err = a.sync()
    check(err is not None and err.code == "26000", "DISCARD ALL drops Parse's statements: %s" % (err and err.fields))
    # A channel name of 64 bytes: truncated to 63, with a NOTICE (LISTEN and NOTIFY alike).
    long = "c" * 64
    res, err = a.query("LISTEN " + long)
    check(err is None and [n.get("C") for n in a.notices] == ["42622"], "LISTEN's long name: %s %s" % (err and err.fields, a.notices))
    res, err = a.query("SELECT pg_listening_channels()")
    check(rows_of(res) == [["c" * 63]], "the channel truncated: %s" % rows_of(res))
    res, err = a.query("NOTIFY " + long)
    check(err is None, "NOTIFY's long name: %s" % (err and err.fields))
    a.terminate()
    C.terminate()


def review_q27(port):
    """Q-R27 (docs/sql-ctr-review.md): settings between sessions and over the protocol."""
    def show(c, name):
        res, err = c.query("SHOW " + name)
        return rows_of(res)[0][0] if err is None else err.code
    # A session's SET LOCAL beside another's transaction: a WARNING, nothing
    # kept, the holder's settings and identity untouched.
    a, b = Client(port), Client(port, user="mallory")
    a.query("BEGIN")
    a.query("SELECT 1")
    res, err = b.query("SET LOCAL work_mem = '33MB'")
    check(err is None and [n.get("C") for n in b.notices] == ["25P01"], "SET LOCAL beside another's transaction warns: %s" % b.notices)
    b.query("SET LOCAL session_authorization = 'whatever'")
    b.query("SET work_mem = '2MB'")
    a.query("COMMIT")
    check(show(a, "work_mem") == "4MB" and show(b, "work_mem") == "2MB", "work_mem kept apart: %s %s" % (show(a, "work_mem"), show(b, "work_mem")))
    res, err = a.query("SELECT session_user")
    check(rows_of(res) == [["tester"]], "the holder's identity kept: %s" % rows_of(res))
    a.query("BEGIN")
    a.query("SET LOCAL work_mem = '1MB'")
    b.query("SET work_mem = '3MB'")
    a.query("COMMIT")
    check(show(a, "work_mem") == "4MB", "the holder's SET LOCAL ends with its transaction: %s" % show(a, "work_mem"))
    b.query("RESET work_mem")

    # ParameterStatus for every change of a reported parameter.
    def status_after(c, sql):
        c.status = {}
        c.query(sql)
        return dict(c.status)
    a.query("SET application_name = 'p0'")
    a.query("BEGIN")
    a.query("SET application_name = 'p1'")
    check(status_after(a, "ROLLBACK") == {"application_name": "p0"}, "ROLLBACK's ParameterStatus")
    check(status_after(a, "SELECT set_config('application_name', 'p2', false)") == {"application_name": "p2"}, "set_config's ParameterStatus")
    st = status_after(a, "SET LOCAL search_path = foo; SELECT 1")
    check(st.get("search_path") == '"$user", public', "a Query's SET LOCAL reported back at its end: %r" % st)
    st = status_after(a, "SET application_name = 'p3'; SELECT 1/0")
    check(st.get("application_name", "p2") == "p2" and show(a, "application_name") == "p2", "a failed Query's SET undone: %r" % st)
    # A transaction aborted: its settings back at once.
    a.query("BEGIN")
    a.query("SET application_name = 'p4'")
    st = status_after(a, "SELECT 1/0")
    check(st == {"application_name": "p2"}, "an abort's ParameterStatus: %r" % st)
    a.query("ROLLBACK")

    # SET LOCAL and set_config(..., true) in a Query of settings only (beside
    # another session's transaction): the Query's implicit block.
    c = Client(port)
    c.query("BEGIN")
    c.query("SELECT 1")
    res, err = a.query("SET LOCAL work_mem = '1MB'; SHOW work_mem")
    check(err is None and rows_of(res) == [["1MB"]] and not a.notices, "SET LOCAL in a Query's block: %s %s" % (rows_of(res), a.notices))
    check(show(a, "work_mem") == "4MB", "the block's end puts it back: %s" % show(a, "work_mem"))
    c.query("COMMIT")
    res, err = a.query("SELECT set_config('work_mem', '1MB', true), current_setting('work_mem')")
    check(rows_of(res) == [["1MB", "1MB"]], "set_config local in its statement: %s" % rows_of(res))
    check(show(a, "work_mem") == "4MB", "and after it: %s" % show(a, "work_mem"))
    # An extended batch's SET undone when the batch fails.
    a.parse("SET work_mem = '7MB'")
    a.bind()
    a.execute()
    a.parse("SELECT 1/0")
    a.bind()
    a.execute()
    res, err = a.sync()
    check(err is not None and show(a, "work_mem") == "4MB", "a failed batch's SET undone: %s" % show(a, "work_mem"))
    # The same beside another's transaction (its settings-only statements
    # run without the database): undone too.
    c.query("BEGIN")
    c.query("SELECT 1")
    a.parse("SET work_mem = '7MB'")
    a.bind()
    a.execute()
    a.parse("SET work_mem = 'bad'")
    a.bind()
    a.execute()
    res, err = a.sync()
    check(err is not None and err.code == "22023" and show(a, "work_mem") == "4MB", "a failed detached batch's SET undone: %s" % show(a, "work_mem"))
    c.query("COMMIT")
    # lock_timeout 0: no limit (the server's default otherwise).
    c.query("BEGIN")
    c.query("SELECT 1")
    a.query("SET lock_timeout = 0")
    a.send(b"Q", b"SELECT 2\0")
    time.sleep(0.5)
    c.query("COMMIT")
    res, err = a.results()
    check(err is None and rows_of(res) == [["2"]], "lock_timeout 0 waits: %s" % (err and err.fields))
    for x in (a, b, c):
        x.terminate()


def startup_and_session(port):
    """The startup's corners and a session's claims (docs/sql-testing-plan.md, V8)."""
    # GSSENCRequest: 'N', then the startup goes on in the clear.
    sock = socket.create_connection(("127.0.0.1", port), timeout=20)
    sock.sendall(struct.pack("!ii", 8, 80877104))
    check(sock.recv(1) == b"N", "GSSENCRequest refused with N")
    body = struct.pack("!i", 196608) + b"user\0tester\0database\0db\0\0"
    sock.sendall(struct.pack("!i", len(body) + 4) + body)
    check(sock.recv(9)[:1] == b"R", "the startup after a refused GSSENCRequest")
    sock.close()
    # A startup message above 10 000 bytes: FATAL 08P01.
    sock = socket.create_connection(("127.0.0.1", port), timeout=20)
    body = struct.pack("!i", 196608) + b"user\0" + b"x" * 20000 + b"\0\0"
    sock.sendall(struct.pack("!i", len(body) + 4) + body)
    data = sock.recv(4096)
    check(data[:1] == b"E" and b"FATAL" in data and b"08P01" in data and b"length out of bounds" in data,
          "an overlong startup message: %r" % data[:80])
    sock.close()
    # The startup's `options`: its -c pairs set the session's settings.
    c = Client(port, params={"options": "-c search_path=foo,public -c application_name=optapp"})
    res, err = c.query("SHOW search_path; SHOW application_name")
    check(err is None and rows_of(res, 0) == [["foo, public"]] and rows_of(res, 1) == [["optapp"]],
          "options' -c pairs: %s %s" % (res, err and err.fields))
    # EXECUTE runs a statement prepared by the protocol's Parse.
    c.parse("SELECT $1::int + 1", name="ps1", types=(23,))
    c.sync()
    res, err = c.query("EXECUTE ps1(41)")
    check(err is None and rows_of(res) == [["42"]], "EXECUTE of a Parse's statement: %s %s" % (res, err and err.fields))
    # Describe of an SQL cursor's portal: its RowDescription.
    res, err = c.query("BEGIN; DECLARE cur CURSOR FOR SELECT 1 AS one, 'x'::text AS two")
    check(err is None, "DECLARE: %s" % (err and err.fields))
    c.send(b"D", b"Pcur\0")
    c.send(b"S")
    desc = None
    while True:
        t, b = c.recv()
        if t == b"T":
            desc = c.row_description(b)
        if t == b"Z":
            break
    check(desc is not None and [(n, oid) for n, oid, _ in desc] == [("one", 23), ("two", 25)], "Describe of a cursor's portal: %r" % desc)
    res, err = c.query("FETCH 1 FROM cur; COMMIT")
    check(err is None and rows_of(res, 0) == [["1", "x"]], "the cursor after its Describe: %s" % res)
    # client_min_messages = error: no notices sent; notice: sent.
    res, err = c.query("SET client_min_messages = error; DROP TABLE IF EXISTS nothere")
    check(err is None and c.notices == [], "no notices under client_min_messages = error: %s" % c.notices)
    res, err = c.query("SET client_min_messages = notice; DROP TABLE IF EXISTS nothere")
    check([n.get("M") for n in c.notices] == ['table "nothere" does not exist, skipping'], "a notice under notice: %s" % c.notices)
    c.terminate()


def stat_activity(port):
    """pg_stat_activity: the server's sessions, as the registry keeps them (SC3).
    Another session's open transaction holds the database, so its states in a
    transaction are seen by itself only (until the parallel sessions)."""
    a = Client(port, user="alice", params={"application_name": "app-a"})
    b = Client(port)
    a.query("CREATE TABLE sa(x int)")
    a.query("BEGIN")
    res, err = a.query("SELECT state, xact_start IS NOT NULL, query_start >= xact_start FROM pg_stat_activity "
                       "WHERE pid = pg_backend_pid()")
    check(err is None and rows_of(res) == [["active", "t", "t"]], "the session's own row: %s %s" % (res, err))
    a.query("INSERT INTO sa VALUES (1)")
    a.query("COMMIT")
    res, err = b.query("SELECT pid, usename, application_name, state, query, xact_start, "
                       "pid = pg_backend_pid(), datname, backend_type FROM pg_stat_activity ORDER BY pid")
    check(err is None, "pg_stat_activity: %s" % err)
    rows = {r[0]: r for r in rows_of(res)}
    ra = rows.get(str(a.pid))
    rb = rows.get(str(b.pid))
    check(ra is not None and ra[1:7] == ["alice", "app-a", "idle", "COMMIT", None, "f"]
          and ra[8] == "client backend", "an idle session, its last statement: %s" % ra)
    check(rb is not None and rb[3] == "active" and rb[6] == "t", "the reading session active: %s" % rb)
    a.terminate()
    for _ in range(50):
        res, err = b.query("SELECT count(*) FROM pg_stat_activity WHERE pid = %d" % a.pid)
        if rows_of(res) == [["0"]]:
            break
        time.sleep(0.05)
    check(rows_of(res) == [["0"]], "an ended session gone: %s" % res)
    b.query("DROP TABLE sa")
    b.terminate()


def notify(port):
    """docs/sql-notify-design.md: LISTEN / NOTIFY between sessions."""
    a, b, c = Client(port), Client(port), Client(port)
    a.query("LISTEN ch")
    b.query("LISTEN ch")
    b.query("LISTEN other")
    res, err = c.query("SELECT pg_backend_pid()")
    # An idle listener receives at once; the sender's ID is its BackendKeyData's.
    c.query("NOTIFY ch, 'one'")
    got = a.wait_notifications()
    check([(n[1], n[2]) for n in got] == [("ch", "one")], "an idle session notified at once: %s" % got)
    check(got and got[0][0] == c.pid, "the sender's process ID: %s, %s" % (got, c.pid))
    b.wait_notifications()
    check([(n[1], n[2]) for n in b.notifications] == [("ch", "one")], "every listener: %s" % b.notifications)
    a.notifications.clear(); b.notifications.clear()
    # At the commit only, duplicates once, in order; a rollback sends none.
    c.query("BEGIN")
    c.query("NOTIFY ch, 'x'")
    c.query("NOTIFY ch, 'y'")
    c.query("NOTIFY ch, 'x'")
    c.query("SELECT pg_notify('other', 'z')")
    check(a.wait_notifications(0.3) == [], "nothing before the commit: %s" % a.notifications)
    c.query("COMMIT")
    got = [(n[1], n[2]) for n in a.wait_notifications()]
    check(got == [("ch", "x"), ("ch", "y")], "at the commit, duplicates once: %s" % got)
    got = [(n[1], n[2]) for n in b.wait_notifications()]
    check(got == [("ch", "x"), ("ch", "y"), ("other", "z")], "each listener its channels: %s" % got)
    a.notifications.clear(); b.notifications.clear()
    c.query("BEGIN")
    c.query("NOTIFY ch, 'gone'")
    c.query("ROLLBACK")
    c.query("BEGIN")
    c.query("SAVEPOINT s")
    c.query("NOTIFY ch, 'undone'")
    c.query("ROLLBACK TO s")
    c.query("NOTIFY ch, 'kept'")
    c.query("COMMIT")
    got = [(n[1], n[2]) for n in a.wait_notifications()]
    check(got == [("ch", "kept")], "a rollback's and ROLLBACK TO's dropped: %s" % got)
    a.notifications.clear(); b.notifications.clear()
    # A listener in a transaction receives at its end, before its ReadyForQuery.
    a.query("BEGIN")
    a.query("SELECT 1")
    c.query("NOTIFY ch, 'later'")
    check(a.wait_notifications(0.3) == [], "not inside a transaction: %s" % a.notifications)
    a.query("COMMIT")
    check([(n[1], n[2]) for n in a.notifications] == [("ch", "later")], "at its end: %s" % a.notifications)
    a.notifications.clear(); b.notifications.clear()
    # The sender listening receives its own; UNLISTEN; LISTEN takes effect at its commit.
    c.query("LISTEN self")
    c.query("NOTIFY self, 'me'")
    check([(n[1], n[2]) for n in c.notifications] == [("self", "me")], "the sender's own: %s" % c.notifications)
    res, err = c.query("SELECT * FROM pg_listening_channels()")
    check(rows_of(res) == [["self"]], "pg_listening_channels: %s %s" % (rows_of(res), err and err.fields))
    b.query("UNLISTEN *")
    b.wait_notifications(0.3)
    b.notifications.clear()   # the ones sent before, read only now
    a.query("BEGIN")
    a.query("UNLISTEN ch")
    c.query("NOTIFY ch, 'still'")
    a.query("COMMIT")
    check([(n[1], n[2]) for n in a.notifications] == [("ch", "still")], "UNLISTEN at its commit: %s" % a.notifications)
    c.query("NOTIFY ch, 'none'")
    check(a.wait_notifications(0.3) == [("ch", "still")] or [(n[1], n[2]) for n in a.notifications] == [("ch", "still")],
          "after UNLISTEN none: %s" % a.notifications)
    check(b.wait_notifications(0.3) == [], "after UNLISTEN * none: %s" % b.notifications)
    # A new session starts and reads while another's write transaction is open.
    a.query("CREATE TABLE nt(k int)")
    a.query("BEGIN")
    a.query("INSERT INTO nt VALUES (1)")
    t0 = time.time()
    d = Client(port)
    d.query("LISTEN ch")
    check(time.time() - t0 < 5, "a session starts during another's write transaction")
    a.query("ROLLBACK")
    a.query("DROP TABLE nt")
    # The limits, PostgreSQL's messages.
    for sql, msg in (("SELECT pg_notify('', 'x')", "channel name cannot be empty"),
                     ("SELECT pg_notify(repeat('c', 64), 'x')", "channel name too long"),
                     ("SELECT pg_notify('ch', repeat('p', 8000))", "payload string too long")):
        res, err = c.query(sql)
        check(err is not None and err.code == "22023" and err.fields.get("M") == msg, "%s: %s" % (sql, err and err.fields))
    for cl in (a, b, c, d):
        cl.terminate()


def temp_left_in_file(db):
    """A server stopped with a session open: its temporary relations are in the
    file, dropped at the next open."""
    for f in (db, db + ".tmp"):
        if os.path.exists(f):
            os.remove(f)
    s = Server("--db", db)
    a = Client(s.port)
    a.query("CREATE TEMP TABLE tl(a int)")
    a.query("INSERT INTO tl VALUES (1)")
    a.query("CHECKPOINT")
    s.stop()
    s = Server("--db", db)
    try:
        c = Client(s.port)
        res, err = c.query("SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'pg_temp%'")
        check(rows_of(res) == [["0"]], "the temporary schemas a stopped server left dropped at the open: %s %s" % (rows_of(res), err and err.fields))
        c.terminate()
    finally:
        s.stop()


def review_q16_shutdown(db):
    """Q-R16: at SIGTERM a statement waiting for the lock is not run; the
    sessions get FATAL 57P01."""
    for f in (db, db + ".tmp"):
        if os.path.exists(f):
            os.remove(f)
    s = Server("--db", db)
    a, b, c = Client(s.port), Client(s.port), Client(s.port)
    a.query("CREATE TABLE f16(k int PRIMARY KEY)")
    a.query("INSERT INTO f16 VALUES (1)")
    a.query("CHECKPOINT")
    a.query("BEGIN")
    a.query("INSERT INTO f16 VALUES (2)")
    b.send(b"Q", b"INSERT INTO f16 VALUES (3)\0")
    time.sleep(0.3)
    s.stop()
    for who, cl in (("in a transaction", a), ("waiting", b), ("idle", c)):
        err = None
        try:
            while True:
                t, body = cl.recv()
                if t == b"E" and err is None:
                    err = PgError(cl.fields(body))
        except (EOFError, OSError):
            pass
        check(isinstance(err, PgError) and err.code == "57P01", "%s: FATAL 57P01 at shutdown: %r" % (who, getattr(err, "fields", err)))
    s = Server("--db", db)
    try:
        c = Client(s.port)
        res, err = c.query("SELECT k FROM f16 ORDER BY k")
        check(rows_of(res) == [["1"]], "neither the open nor the waiting statement written: %s" % rows_of(res))
        c.terminate()
    finally:
        s.stop()


def checkpoint_interval(db):
    """V8, kb/embedded-sql.md: "msqld checkpoints every --checkpoint-interval
    seconds (60) and when it stops"; a commit alone is not written."""
    for f in (db, db + ".tmp"):
        if os.path.exists(f):
            os.remove(f)
    s = Server("--db", db, "--checkpoint-interval", "1")
    try:
        c = Client(s.port)
        c.query("CREATE TABLE ci(a int)")
        c.query("INSERT INTO ci VALUES (1)")
        deadline = time.time() + 10
        while not os.path.exists(db) and time.time() < deadline:
            time.sleep(0.1)
        check(os.path.exists(db), "the file written within the interval, the server running")
        # The file's database has the commit: read it in another server.
        copy = db + ".copy"
        shutil.copyfile(db, copy)
        other = Server("--db", copy)
        try:
            o = Client(other.port)
            res, err = o.query("SELECT count(*) FROM ci")
            check(rows_of(res) == [["1"]], "the interval's write holds the commit: %s %s" % (rows_of(res), err and err.fields))
            o.terminate()
        finally:
            other.stop()
        c.terminate()
    finally:
        s.stop()
    s = Server("--db", db, "--checkpoint-interval", "3600")
    try:
        c = Client(s.port)
        c.query("INSERT INTO ci VALUES (2)")
        before = os.path.getmtime(db)
        time.sleep(1.5)
        check(os.path.getmtime(db) == before, "a commit alone does not write the file")
        c.terminate()
    finally:
        s.stop()
    check(os.path.getmtime(db) != before, "the server writes the file when it stops")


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
        # Q-R9: an unauthenticated client's message over 64 KB is refused,
        # not buffered.
        sock = socket.create_connection(("127.0.0.1", s.port), timeout=20)
        body = struct.pack("!i", 196608) + b"user\0nobody\0\0"
        sock.sendall(struct.pack("!i", len(body) + 4) + body)
        first = sock.recv(4096)
        check(first[:1] == b"R", "the SASL request: %r" % first[:20])
        sock.sendall(b"p" + struct.pack("!i", 1 << 30) + b"\0" * 65536)
        answer = sock.recv(4096)
        check(answer[:1] == b"E" and b"08P01" in answer, "a 1 GB authentication message refused: %r" % answer[:60])
        sock.close()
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
        review_q9(s.port)
        review_q16(s.port)
        review_q19(s.port)
        temp_tables(s.port)
        notify(s.port)
        stat_activity(s.port)
        copy(s.port)
        review_q21(s.port)
        review_q26(s.port)
        review_q27(s.port)
        startup_and_session(s.port)
        # Q-R23: jsonb with numbers, read again by the next server (a fresh
        # process: its Writ numeric registered before any jsonb is parsed).
        c = Client(s.port)
        c.query("CREATE TABLE jq (id int, j jsonb)")
        c.query("""INSERT INTO jq VALUES (1, '[3]'), (2, '[1]'), (3, '{"a": 2.50}')""")
        c.terminate()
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
        res, err = c.query("SELECT id, j, j -> 0 FROM jq ORDER BY j")
        check(rows_of(res) == [["2", "[1]", "1"], ["1", "[3]", "3"], ["3", '{"a": 2.50}', None]] and err is None,
              "stored jsonb's numbers in a new process: %s %s" % (rows_of(res), err and err.fields))
        res, err = c.query("SELECT count(DISTINCT j) FROM jq")
        check(rows_of(res) == [["3"]], "stored jsonb's DISTINCT in a new process: %s" % rows_of(res))
        c.query("CREATE INDEX jqi ON jq (j)")
        res, err = c.query("SELECT id FROM jq WHERE j = '[1]'")
        check(rows_of(res) == [["2"]], "an index of stored jsonb built by a new process: %s %s" % (rows_of(res), err and err.fields))
        c.terminate()
    finally:
        s.stop()

    review_q16_shutdown(os.path.join(WORK, "q16.mdb"))
    temp_left_in_file(os.path.join(WORK, "tl.mdb"))
    checkpoint_interval(os.path.join(WORK, "ci.mdb"))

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
