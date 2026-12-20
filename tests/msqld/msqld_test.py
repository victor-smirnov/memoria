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
import random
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


def _any_tracer():
    # Yama's ptrace_scope 1: a test's watchdog (a sibling, not an ancestor)
    # may attach gdb to the server for its stacks.
    try:
        import ctypes
        ctypes.CDLL(None, use_errno=True).prctl(0x59616d61, ctypes.c_ulong(-1), 0, 0, 0)
    except Exception:
        pass


class Server:
    def __init__(self, *args):
        # MSQLD_ARGS: more arguments for every server (msqld.protocol_threads:
        # "--threads 4", the sessions spread over threads, P3.2).
        extra = os.environ.get("MSQLD_ARGS", "").split()
        # MSQLD_STORE: a new database's store where the test names none
        # (msqld.protocol_swmr: swmr).
        if os.environ.get("MSQLD_STORE") and "--store" not in args:
            extra += ["--store", os.environ["MSQLD_STORE"]]
        self.p = subprocess.Popen([MSQLD, *extra, "--superuser-for-unknown", "--listen", "127.0.0.1:0", *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
                                  preexec_fn=_any_tracer)
        line = self.p.stdout.readline()
        if "listening on" not in line:
            sys.stderr.write("msqld did not start: %r %s\n" % (line, self.p.stderr.read()))
            sys.exit(1)
        self.port = int(line.split("127.0.0.1:")[1].split(",")[0])

    def stop(self):
        self.p.send_signal(signal.SIGTERM)
        code = self.p.wait(timeout=30)
        self.err = self.p.stderr.read()
        check(code == 0, "msqld exits 0 at SIGTERM (was %s): %s" % (code, self.err))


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
                elif kind == 3:   # pg_hba.conf's password: cleartext (CL6)
                    self.send(b"p", (password or "").encode() + b"\0")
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
                     ("SELECT 1 +", "11")]:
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
    # One writer at a time (P4, the OLTP store): a reader does not wait, it
    # reads the last commit; a writer waits for the other's end.
    t0 = time.time()
    res, err = b.query("SELECT v FROM acc")
    check(err is None and rows_of(res) == [["10"]] and time.time() - t0 < 0.15,
          "a reader beside another's write does not wait: %s %s" % (rows_of(res) if res else res, err and err.fields))
    t0 = time.time()
    res, err = b.query("UPDATE acc SET v = 15 WHERE k = 1")
    check(err is not None and err.code == "55P03", "another session's transaction holds the writer: %s" % (err and err.fields))
    check(time.time() - t0 >= 0.18, "it waited for the lock_timeout")
    a.query("COMMIT")
    res, err = b.query("SELECT v FROM acc")
    check(rows_of(res) == [["20"]], "the commit seen after: %s" % rows_of(res))

    # A waiter canceled by CancelRequest.
    a.query("BEGIN")
    a.query("UPDATE acc SET v = 20 WHERE k = 1")
    b.query("SET lock_timeout = '20s'")
    b.send(b"Q", b"UPDATE acc SET v = 16 WHERE k = 1\0")
    time.sleep(0.3)
    cancel = socket.create_connection(("127.0.0.1", port))
    cancel.sendall(struct.pack("!iiii", 16, 80877102, b.pid, b.key))
    cancel.close()
    res, err = b.results()
    check(err is not None and err.code == "57014", "a waiter canceled: %s" % (err and err.fields))

    res, err = b.query("SELECT 1")
    check(err is None, "the canceled session runs its next statement: %s" % (err and err.fields))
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
              "select " + "1+" * 20000 + "1", "select " + "array[" * 3000 + "1" + "]" * 3000,
              # X-R10 (docs/system-review.md): nestings not counted before, each killed the server.
              "select " + "case when true then " * 3000 + "1" + " end" * 3000,
              "select " + "case when true then (" * 199 + "1" + ") end" * 199,
              "select 1" + " union select 1" * 20000]:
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
        res, err = b.query("UPDATE q16 SET v = 3 WHERE k = 1")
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
    # The other session's schema is in its own store (docs/session-store-design.md,
    # SS-2): not in this session's pg_namespace (PostgreSQL's lists it).
    res, err = b.query("SELECT count(*) FROM pg_namespace WHERE nspname = '%s'" % a_schema)
    check(rows_of(res) == [["0"]], "another session's temporary schema not seen: %s %s" % (rows_of(res), err and err.fields))
    res, err = b.query("SELECT pg_is_other_temp_schema(pg_my_temp_schema())")
    check(rows_of(res) == [["f"]], "pg_is_other_temp_schema: %s %s" % (rows_of(res), err and err.fields))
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
        res, err = b.query("INSERT INTO q21w VALUES (2)")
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
    S.send(b"Q", b"INSERT INTO q26w VALUES (5)\0")
    time.sleep(0.3)
    res, err = C.query("SELECT state, query, wait_event_type FROM pg_stat_activity WHERE pid = %d" % S.pid)
    check(rows_of(res) == [["active", "INSERT INTO q26w VALUES (5)", "Lock"]], "a waiting session's activity: %s" % rows_of(res))
    C.query("COMMIT")
    res, err = S.results()
    check(err is None, "the waiter runs after: %s" % (err and err.fields))
    res, err = S.query("SELECT count(*) FROM q26w")
    check(rows_of(res) == [["2"]], "both rows: %s" % rows_of(res))
    res, err = L.query("SELECT state, wait_event_type FROM pg_stat_activity WHERE pid = %d" % S.pid)
    check(rows_of(res) == [["idle", None]], "after the wait: %s" % rows_of(res))
    C.query("BEGIN")
    C.query("INSERT INTO q26w VALUES (2)")
    S.query("SET statement_timeout = 200")
    t0 = time.time()
    res, err = S.query("INSERT INTO q26w VALUES (6)")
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


def review_q31(port):
    """Q-R31 (docs/sql-ctr-review.md): statements that nested past the stack end in 54001, msqld lives."""
    c = Client(port)
    for n, kind in ((2100, ""), (5000, ""), (5000, "NOT MATERIALIZED ")):
        q = "WITH " + ", ".join(["c0 AS (SELECT 1 AS x)"] + ["c%d AS %s(SELECT x FROM c%d)" % (i, kind, i - 1) for i in range(1, n)])
        for prefix in ("", "EXPLAIN "):
            res, err = c.query(prefix + q + " SELECT * FROM c%d" % (n - 1))
            check(err is not None and err.code == "54001", "a chain of %d CTEs (%s%s): %s" % (n, prefix, kind, err and err.fields))
    res, err = c.query("SELECT 1")
    check(err is None and rows_of(res) == [["1"]], "msqld after the chains: %s" % (err and err.fields))


def review_q32(port):
    """Q-R32 (docs/sql-ctr-review.md): the protocol: version negotiation, portals
    across aborts and ROLLBACK TO, CHECKPOINT in an implicit transaction, tags."""
    # NegotiateProtocolVersion: the whole version (3.0), not the minor number.
    sock = socket.create_connection(("127.0.0.1", port), timeout=20)
    body = struct.pack("!i", 0x30002) + b"user\0tester\0_pq_.x\0y\0\0"
    sock.sendall(struct.pack("!i", len(body) + 4) + body)
    first = b""
    while len(first) < 5 or len(first) < 1 + struct.unpack("!i", first[1:5])[0]:
        first += sock.recv(4096)
    check(first[:1] == b"v" and struct.unpack("!ii", first[5:13]) == (0x30000, 1) and b"_pq_.x" in first,
          "NegotiateProtocolVersion 3.0 and the option: %r" % first[:40])
    sock.close()

    c = Client(port)
    c.query("CREATE TABLE q32 (a int)")
    c.query("INSERT INTO q32 SELECT * FROM generate_series(1, 10)")
    # A suspended portal in an aborted transaction: 25P02.
    c.query("BEGIN")
    c.parse("SELECT a FROM q32 ORDER BY a")
    c.bind(portal="p")
    c.execute("p", 2)
    res, err = c.sync()
    check(err is None and res[-1][2] == "SUSPENDED", "a suspended portal: %s" % (res, ))
    res, err = c.query("SELECT 1/0")
    c.execute("p", 1)
    res, err = c.sync()
    check(err is not None and err.code == "25P02", "a portal in an aborted transaction: %s %s" % (res, err and err.fields))
    c.query("ROLLBACK")
    # Its tag counts the last Execute's rows; a finished portal's SELECT 0.
    c.query("BEGIN")
    c.parse("SELECT a FROM q32 ORDER BY a")
    c.bind(portal="p")
    c.execute("p", 3)
    c.execute("p", 0)
    c.execute("p", 0)
    res, err = c.sync()
    tags = [r[2] for r in res if r[2] not in ("PARSE", "BIND")]
    check(err is None and tags == ["SUSPENDED", "SELECT 7", "SELECT 0"], "portal tags: %s" % tags)
    # ROLLBACK TO ends the portals: 34000 after.
    # (The table made before the savepoint: an OLTP store's ROLLBACK TO undoes rows, not DDL.)
    c.query("CREATE TABLE q32b AS SELECT * FROM generate_series(1, 100) a")
    c.query("SAVEPOINT s")
    c.parse("SELECT a FROM q32b")
    c.bind(portal="r")
    c.execute("r", 2)
    c.sync()
    c.query("ROLLBACK TO s")
    c.execute("r", 1)
    res, err = c.sync()
    check(err is not None and err.code == "34000", "a portal after ROLLBACK TO: %s" % (err and err.fields))
    c.query("ROLLBACK")
    # CHECKPOINT in a Query does not commit its implicit transaction.
    res, err = c.query("INSERT INTO q32 VALUES (100); CHECKPOINT; SELECT 1/0")
    check(err is not None and err.code == "22012", "the Query fails: %s" % (err and err.fields))
    res, err = c.query("SELECT count(*) FROM q32 WHERE a = 100")
    check(rows_of(res) == [["0"]], "CHECKPOINT kept the Query's transaction: %s" % rows_of(res))
    # pg_stat_activity.query: 1023 bytes, at a character's start.
    o = Client(port)
    o.query("SELECT '" + "\u00e9" * 1000 + "' AS x")
    res, err = c.query("SELECT length(query), octet_length(query) FROM pg_stat_activity WHERE pid = %d" % o.pid)
    check(rows_of(res) == [["515", "1022"]], "pg_stat_activity's query cut: %s" % rows_of(res))
    o.terminate()
    c.terminate()


def review_q35(port):
    """Q-R35 (docs/sql-ctr-review.md): now() is the transaction's, to_char of a date not shifted by the zone."""
    c = Client(port)
    c.query("BEGIN")
    a = rows_of(c.query("SELECT now()::text, current_date::text, localtimestamp::text")[0])
    time.sleep(0.2)
    b = rows_of(c.query("SELECT now()::text, current_date::text, localtimestamp::text")[0])
    c.query("COMMIT")
    check(a == b, "now() in a transaction: %s %s" % (a, b))
    d = rows_of(c.query("SELECT now()::text")[0])
    check(d != a, "now() of the next transaction: %s" % d)
    c.query("SET TIME ZONE 'America/Los_Angeles'")
    res, err = c.query("SELECT to_char(date '2020-03-08', 'YYYY-MM-DD'), to_char(to_date('2020-03-08', 'YYYY-MM-DD'), 'YYYY-MM-DD')")
    check(rows_of(res) == [["2020-03-08", "2020-03-08"]], "to_char of a date under a zone: %s" % rows_of(res))
    c.terminate()


def review_q38(port):
    """Q-R38 (docs/sql-ctr-review.md): a DML portal's tags count each Execute's rows; one of no rows run again is 55000."""
    c = Client(port)
    c.query("CREATE TABLE q38 (id int)")
    c.query("BEGIN")
    c.parse("INSERT INTO q38 SELECT g FROM generate_series(1, 5) g RETURNING id")
    c.bind(portal="p")
    c.execute("p", 2)
    c.execute("p", 2)
    c.execute("p", 2)
    c.execute("p", 2)
    res, err = c.sync()
    tags = [r[2] for r in res if r[2] not in ("PARSE", "BIND")]
    check(err is None and tags == ["SUSPENDED", "SUSPENDED", "INSERT 0 1", "INSERT 0 0"], "DML portal tags: %s %s" % (tags, err and err.fields))
    c.query("COMMIT")
    c.parse("DELETE FROM q38 WHERE id > 3")
    c.bind(portal="")
    c.execute("", 0)
    c.execute("", 0)
    res, err = c.sync()
    tags = [r[2] for r in res if r[2] not in ("PARSE", "BIND")]
    check(err is not None and err.code == "55000" and tags == ["DELETE 2"], "a finished portal of no rows: %s %s" % (tags, err and err.fields))
    res, err = c.query("SELECT count(*) FROM q38")
    check(rows_of(res) == [["5"]], "the failed batch undone: %s" % rows_of(res))
    # A view's and a catalog's DML: not "does not exist".
    c.query("CREATE VIEW q38v AS SELECT DISTINCT * FROM q38")   # not automatically updatable (P1a)
    for q, code in [("INSERT INTO q38v VALUES (1)", "55000"), ("UPDATE q38v SET id = 1", "55000"), ("DELETE FROM q38v", "55000"),
                    ("TRUNCATE q38v", "42809"), ("DELETE FROM pg_class WHERE false", "42501"), ("TRUNCATE pg_class", "42501")]:
        res, err = c.query(q)
        check(err is not None and err.code == code, "%s: %s" % (q, err and err.fields))
    c.terminate()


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
    # Savepoints on both stores (OLTP's an undo log since F4); 0A000 accepted for a store without.
    res, err = c.query("SAVEPOINT s")
    savepoints = err is None
    check(savepoints or err.fields.get("C") == "0A000", "SAVEPOINT: done or 0A000: %s" % (err and err.fields))
    c.query("NOTIFY ch, 'undone'")
    c.query("ROLLBACK TO s")
    c.query("NOTIFY ch, 'kept'")
    c.query("COMMIT")
    got = [(n[1], n[2]) for n in a.wait_notifications(0.5 if not savepoints else 5)]
    check(got == ([("ch", "kept")] if savepoints else []), "a rollback's and ROLLBACK TO's dropped: %s" % got)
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
    # S-R7: a temporary sequence and serial too, with values taken.
    a.query("CREATE TEMP SEQUENCE tq")
    a.query("SELECT nextval('tq')")
    a.query("CREATE TEMP TABLE ts(id serial, v int)")
    a.query("INSERT INTO ts(v) VALUES (1)")
    a.query("CHECKPOINT")
    s.stop()
    s = Server("--db", db)
    try:
        c = Client(s.port)
        res, err = c.query("SELECT count(*) FROM pg_namespace WHERE nspname LIKE 'pg_temp%'")
        check(rows_of(res) == [["0"]], "the temporary schemas a stopped server left dropped at the open: %s %s" % (rows_of(res), err and err.fields))
        res, err = c.query("SELECT count(*) FROM pg_class WHERE relkind = 'S'")
        check(rows_of(res) == [["0"]], "the temporary sequences dropped with them: %s %s" % (rows_of(res), err and err.fields))
        c.query("CREATE TEMP SEQUENCE tq START 5")
        res, err = c.query("SELECT nextval('tq')")
        check(rows_of(res) == [["5"]], "a temporary sequence made again under the name: %s %s" % (rows_of(res), err and err.fields))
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
    s = Server("--db", db, "--store", "memory", "--checkpoint-interval", "1")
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
    s = Server("--db", db, "--store", "memory", "--checkpoint-interval", "3600")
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
    # S-R14: a SELECT nextval commits (S2): the interval's write holds it.
    s = Server("--db", db, "--store", "memory", "--checkpoint-interval", "1")
    try:
        c = Client(s.port)
        c.query("CREATE SEQUENCE cs")
        time.sleep(2.5)
        before = os.path.getmtime(db)
        res, err = c.query("SELECT nextval('cs'), nextval('cs')")
        check(rows_of(res) == [["1", "2"]], "nextval: %s %s" % (rows_of(res), err and err.fields))
        deadline = time.time() + 10
        while os.path.getmtime(db) == before and time.time() < deadline:
            time.sleep(0.1)
        check(os.path.getmtime(db) != before, "a SELECT nextval's commit written by the interval")
        c.terminate()
    finally:
        s.p.kill()
        s.p.wait()
    s = Server("--db", db, "--store", "memory")
    try:
        c = Client(s.port)
        res, err = c.query("SELECT nextval('cs')")
        check(rows_of(res) == [["3"]], "after kill -9, the values the interval wrote kept: %s %s" % (rows_of(res), err and err.fields))
        c.terminate()
    finally:
        s.stop()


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
        # Q-R32: a second SSLRequest inside TLS is an unknown protocol, not a
        # second handshake (it took the TLS stream for TCP: a crash).
        sock = socket.create_connection(("127.0.0.1", s.port), timeout=20)
        sock.sendall(struct.pack("!ii", 8, 80877103))
        check(sock.recv(1) == b"S", "TLS accepted")
        ctx = ssl.create_default_context()
        ctx.check_hostname = False
        ctx.verify_mode = ssl.CERT_NONE
        tsock = ctx.wrap_socket(sock)
        tsock.sendall(struct.pack("!ii", 8, 80877103))
        answer = tsock.recv(4096)
        check(answer[:1] == b"E" and b"0A000" in answer and b"unsupported frontend protocol 1234.5679" in answer,
              "a second SSLRequest: %r" % answer[:80])
        tsock.close()
        c = Client(s.port, user="alice", password="pencil", tls=True)
        res, err = c.query("SELECT 'still here' AS x")
        check(rows_of(res) == [["still here"]], "msqld after a second SSLRequest")
        c.terminate()
    finally:
        s.stop()


def role_login(passwords):
    # G7c (docs/sql-pg-gaps-design.md, R5): a role of the database logs in by
    # its password, needs LOGIN, a VALID UNTIL not past, a free CONNECTION LIMIT;
    # with --passwords too, a role without one by the file's entry.
    for args in ((), ("--passwords", passwords)):
        s = Server(*args)
        try:
            admin_pw = "pencil" if args else None
            a = Client(s.port, user="alice" if args else "tester", password=admin_pw)
            res, err = a.query("CREATE ROLE r_nologin; CREATE ROLE r_pw LOGIN PASSWORD 'secret'; "
                               "CREATE ROLE r_old LOGIN PASSWORD 'x' VALID UNTIL '2000-01-01'; "
                               "CREATE ROLE r_lim LOGIN CONNECTION LIMIT 1; CREATE USER r_plain")
            check(err is None, "roles made: %s" % (err and err.fields))
            # r_nologin with --passwords: no entry, its password fails first (PostgreSQL's order).
            for user, pw, code in (("r_nologin", "x", "28P01" if args else "28000"), ("r_pw", "wrong", "28P01"), ("r_old", "x", "28P01")):
                try:
                    Client(s.port, user=user, password=pw)
                    check(False, "%s refused" % user)
                except PgError as e:
                    check(e.code == code and e.fields.get("S") == "FATAL", "%s: %s for %s" % (code, e.fields, user))
            c = Client(s.port, user="r_pw", password="secret")
            res, err = c.query("SELECT current_user, session_user")
            check(rows_of(res) == [["r_pw", "r_pw"]], "a role's password: %s" % rows_of(res))
            c.terminate()
            if not args:
                c = Client(s.port, user="r_plain")
                res, err = c.query("SELECT current_user")
                check(rows_of(res) == [["r_plain"]], "a role with no password, trust: %s" % rows_of(res))
                c.terminate()
            else:
                try:
                    Client(s.port, user="r_plain", password="any")
                    check(False, "a role with no password, no entry, refused")
                except PgError as e:
                    check(e.code == "28P01", "28P01 for r_plain: %s" % e.fields)
            if not args:
                l1 = Client(s.port, user="r_lim")
                try:
                    Client(s.port, user="r_lim")
                    check(False, "CONNECTION LIMIT 1: a second session refused")
                except PgError as e:
                    check(e.code == "53300" and "too many connections for role" in e.fields.get("M", ""), "53300: %s" % e.fields)
                l1.terminate()
                ok = False
                for _ in range(100):
                    try:
                        Client(s.port, user="r_lim").terminate()
                        ok = True
                        break
                    except PgError:
                        time.sleep(0.05)
                check(ok, "CONNECTION LIMIT 1: a session after the first ended")
            a.terminate()
        finally:
            s.stop()


def oltp_durable(db):
    """P0 (docs/msqld-parallelism-design.md): a new file is an OLTP store by
    default, each commit durable: a server killed (-9) loses none of them; a
    savepoint is 0A000."""
    if os.path.exists(db):
        os.remove(db)
    s = Server("--db", db)
    try:
        c = Client(s.port)
        c.query("CREATE TABLE od(a int)")
        c.query("INSERT INTO od VALUES (1), (2)")
        c.query("BEGIN")
        c.query("INSERT INTO od VALUES (3)")
        c.query("COMMIT")
        c.query("BEGIN")
        c.query("INSERT INTO od VALUES (4)")
        # Savepoints by the undo log (F4); the block then killed with the server.
        res, err = c.query("SAVEPOINT s")
        check(err is None, "OLTP: SAVEPOINT: %s" % (err and err.fields))
        c.query("INSERT INTO od VALUES (5)")
        c.query("ROLLBACK TO s")
        res, err = c.query("SELECT count(*) FROM od")
        check(rows_of(res) == [["4"]], "OLTP: ROLLBACK TO undoes the rows after: %s %s" % (rows_of(res), err and err.fields))
        c.query("ROLLBACK")
    finally:
        s.p.kill()
        s.p.wait()
    s = Server("--db", db)
    try:
        c = Client(s.port)
        res, err = c.query("SELECT count(*) FROM od")
        check(rows_of(res) == [["3"]], "OLTP: the commits kept after kill -9: %s %s" % (rows_of(res), err and err.fields))
        c.terminate()
    finally:
        s.stop()


def oltp_no_sync(db):
    """msqld --no-sync (PostgreSQL's fsync = off): each commit a consistency
    point without a device flush, read at once by the sessions of every
    thread. A durable commit's group commit waited for its flush while
    another session's open writer held the store's writer (that session
    waiting for the first one's advisory lock): no such wait here."""
    if os.path.exists(db):
        os.remove(db)
    s = Server("--db", db, "--store", "oltp", "--no-sync")
    try:
        a = Client(s.port)
        b = Client(s.port)
        a.query("CREATE TABLE ns(a int)")
        a.query("INSERT INTO ns VALUES (1)")
        res, err = b.query("SELECT count(*) FROM ns")
        check(rows_of(res) == [["1"]], "--no-sync: a commit read by another session: %s %s" % (rows_of(res), err and err.fields))
        # a holds the lock and the writer; b waits for the writer, then for the lock.
        a.query("BEGIN")
        a.query("SELECT pg_advisory_xact_lock(7)")
        a.query("INSERT INTO ns VALUES (2)")
        got = {}
        def second():
            b.query("BEGIN")
            b.query("INSERT INTO ns VALUES (3)")
            got["lock"] = b.query("SELECT pg_advisory_xact_lock(7)")
            got["commit"] = b.query("COMMIT")
        t = threading.Thread(target=second)
        t.start()
        time.sleep(0.3)
        res, err = a.query("COMMIT")
        check(err is None, "--no-sync: COMMIT of the lock's holder: %s" % (err and err.fields))
        t.join(10)
        check(not t.is_alive() and got.get("commit", (None, 1))[1] is None,
              "--no-sync: the second session took the lock and committed: %s" % got)
        res, err = a.query("SELECT count(*) FROM ns")
        check(rows_of(res) == [["3"]], "--no-sync: the commits read: %s %s" % (rows_of(res), err and err.fields))
        a.terminate()
        b.terminate()
    finally:
        s.stop()
    s = Server("--db", db, "--store", "oltp")
    try:
        c = Client(s.port)
        res, err = c.query("SELECT count(*) FROM ns")
        check(rows_of(res) == [["3"]], "--no-sync: the commits after a restart: %s %s" % (rows_of(res), err and err.fields))
        c.terminate()
    finally:
        s.stop()


def readers_beside_writers(db):
    """P3.2 (docs/msqld-parallelism-design.md): with threads, the sessions
    spread over them, readers of other threads read whole commits with the
    catalog that goes with them while writers commit and change the catalog;
    reads of a prepared statement and in a transaction block too."""
    if os.path.exists(db):
        os.remove(db)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--db", db, *threads)
    try:
        c = Client(s.port)
        c.query("CREATE TABLE rw(k int PRIMARY KEY, v int)")
        c.query("INSERT INTO rw SELECT g, 0 FROM generate_series(1, 300) g")
        done = threading.Event()
        errors = []
        reads = [0]
        lock = threading.Lock()

        def reader(i):
            r = Client(s.port)
            last = -1
            prepared = i % 2 == 1
            if prepared:
                r.parse("SELECT count(*), min(v), max(v) FROM rw", name="q")
            while not done.is_set():
                if prepared:
                    r.bind([], name="q", portal="")
                    r.execute("", 0)
                    res, err = r.sync()
                    got = [x[1] for x in res if x[1]]
                    row = got[0][0] if got and not err else None
                    row = [v.decode() for v in row] if row else None
                elif i % 3 == 0:
                    # In a transaction block: the session's own (home) thread.
                    r.query("BEGIN")
                    res, err = r.query("SELECT count(*), min(v), max(v) FROM rw")
                    r.query("COMMIT")
                    row = rows_of(res)[0] if res and not err else None
                else:
                    res, err = r.query("SELECT count(*), min(v), max(v) FROM rw")
                    row = rows_of(res)[0] if res and not err else None
                if row is None:
                    errors.append("reader %d: %s" % (i, err and err.fields))
                    break
                n, lo, hi = int(row[0]), int(row[1]), int(row[2])
                if n != 300 or lo != hi or lo < last:
                    errors.append("reader %d: not one commit's rows, or back: %s after %d" % (i, row, last))
                    break
                last = lo
                res, err = r.query("SELECT * FROM rw WHERE k = 1")
                if err is not None or len(rows_of(res)) != 1:
                    errors.append("reader %d: row 1: %s" % (i, err and err.fields))
                    break
                with lock:
                    reads[0] += 1
            r.terminate()

        threads = [threading.Thread(target=reader, args=(i,)) for i in range(6)]
        for t in threads:
            t.start()
        w = Client(s.port)
        for v in range(1, 61):
            res, err = w.query("UPDATE rw SET v = %d" % v)
            if err is not None:
                errors.append("writer: %s" % err.fields)
                break
            if v % 20 == 0:
                w.query("ALTER TABLE rw ADD COLUMN c%d int DEFAULT %d" % (v, v))
        time.sleep(0.2)
        done.set()
        for t in threads:
            t.join(60)
        check(not errors, "readers beside writers (P3.2): %s" % errors[:3])
        check(reads[0] >= 30, "readers beside writers: reads made: %d" % reads[0])
        res, err = c.query("SELECT min(v), max(v), count(*), max(c60) FROM rw")
        check(rows_of(res) == [["60", "60", "300", "60"]], "readers beside writers: the last commit: %s" % rows_of(res))
        # A write after reads on another thread, by the same session.
        res, err = c.query("SELECT count(*) FROM rw")
        res, err = c.query("UPDATE rw SET v = 61 WHERE k = 1")
        check(err is None and res[-1][2] == "UPDATE 1", "a write after reads: %s %s" % (res, err and err.fields))
        w.terminate()
        c.terminate()
    finally:
        s.stop()


def writing_ctes_beside(db):
    """P3.2: a SELECT whose WITH has a data-modifying CTE writes (pg-boss's
    complete: WITH results AS (UPDATE ... RETURNING id) SELECT count(*) FROM
    results). From a session of any thread it runs on the database's thread,
    by Query and by Parse/Bind/Execute; it was refused on the others (0A000,
    "a statement that writes runs on the database's own thread")."""
    if os.path.exists(db):
        os.remove(db)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--db", db, *threads)
    try:
        c = Client(s.port)
        c.query("CREATE TABLE wc(k int PRIMARY KEY, v int)")
        c.query("INSERT INTO wc VALUES (1, 0), (2, 0)")
        # Sessions on every thread (they are spread over them).
        clients = [Client(s.port) for _ in range(8)]
        errors = []
        for i, r in enumerate(clients):
            res, err = r.query("WITH u AS (UPDATE wc SET v = v + 1 WHERE k = ANY('{1,2}'::int[]) RETURNING k) SELECT count(*) FROM u")
            if err is not None or rows_of(res) != [["2"]]:
                errors.append("query %d: %s %s" % (i, res, err and err.fields))
            r.parse("WITH d AS (DELETE FROM wc WHERE k = $1 RETURNING k), i AS (INSERT INTO wc VALUES ($1, $2) RETURNING k) "
                    "SELECT (SELECT count(*) FROM d), (SELECT count(*) FROM i)", types=(23, 23))
            r.bind([100 + i, i])
            r.execute()
            res, err = r.sync()
            got = [x[1] for x in res if x[1]]
            if err is not None or not got or [v.decode() for v in got[0][0]] != ["0", "1"]:
                errors.append("execute %d: %s %s" % (i, res, err and err.fields))
        check(not errors, "writing CTEs from every thread: %s" % errors[:3])
        res, err = c.query("SELECT v FROM wc WHERE k <= 2 ORDER BY k")
        check(rows_of(res) == [["8"], ["8"]], "writing CTEs: the updates: %s" % rows_of(res))
        res, err = c.query("SELECT count(*) FROM wc WHERE k >= 100")
        check(rows_of(res) == [["8"]], "writing CTEs: the inserts: %s" % rows_of(res))
        for r in clients:
            r.terminate()
        c.terminate()
    finally:
        s.stop()


def domains(db):
    """P3.4 (docs/msqld-parallelism-design.md): the threads on the domains
    given, msql_domains lists them with their caches, msql_set_domains
    changes them; a wrong list is refused with the core it names."""
    allowed = sorted(os.sched_getaffinity(0))
    bad = subprocess.run([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--domains", "%d" % (max(allowed) + 1000)], capture_output=True, text=True, timeout=30)
    check(bad.returncode == 2 and "is not one the process may run on" in bad.stderr, "--domains refused: %s %r" % (bad.returncode, bad.stderr))
    if len(allowed) < 2:
        return
    if os.path.exists(db):
        os.remove(db)
    half = len(allowed) // 2
    spec = "%s; %s" % (",".join(map(str, allowed[:half])), ",".join(map(str, allowed[half:])))
    extra = os.environ.get("MSQLD_ARGS", "")
    threads = [] if "--threads" in extra else ["--threads", "4"]
    s = Server("--db", db, *threads, "--domains", spec)
    try:
        c = Client(s.port)
        res, err = c.query("SELECT domain, node, threads FROM pg_catalog.msql_domains ORDER BY domain")
        rows = rows_of(res)
        check(err is None and len(rows) == 2 and sum(int(r[2]) for r in rows) == 4, "msql_domains: %s %s" % (rows, err and err.fields))
        c.query("CREATE TABLE d(k int PRIMARY KEY, v text)")
        c.query("INSERT INTO d SELECT g, repeat('x', 100) FROM generate_series(1, 2000) g")
        # Readers spread over the threads: their domains' caches take blocks.
        readers = [Client(s.port) for _ in range(8)]
        for r in readers:
            for k in range(1, 2000, 97):
                r.query("SELECT v FROM d WHERE k = %d" % k)
        res, err = c.query("SELECT domain, cache_bytes FROM msql_domains ORDER BY domain")
        rows = rows_of(res)
        check(err is None and len(rows) == 2 and all(r[1] is not None and int(r[1]) > 0 for r in rows),
              "msql_domains' caches used: %s %s" % (rows, err and err.fields))
        # Changed: one domain of every core; the sessions keep reading.
        res, err = c.query("SELECT msql_set_domains('numa')")
        check(err is None and rows_of(res)[0][0].endswith("@0"), "msql_set_domains: %s %s" % (res, err and err.fields))
        res, err = c.query("SELECT count(*), sum(threads) FROM msql_domains")
        check(rows_of(res) == [["1", "4"]], "msql_domains after a change: %s" % rows_of(res))
        for r in readers:
            # (count(v) reads the rows: count(*) is the table's size)
            res, err = r.query("SELECT count(v) FROM d")
            check(err is None and rows_of(res) == [["2000"]], "a read after a change of the domains: %s %s" % (rows_of(res), err and err.fields))
        res, err = c.query("SELECT domain, cache_bytes FROM msql_domains")
        check(err is None and rows_of(res)[0][1] is not None and int(rows_of(res)[0][1]) > 0,
              "the new domain's cache used: %s %s" % (rows_of(res), err and err.fields))
        # Refused, nothing changed.
        res, err = c.query("SELECT msql_set_domains('%d-%d; %d')" % (allowed[0], allowed[-1], allowed[0]))
        check(err is not None and err.code == "22023" and "core %d is in domains 1 and 2" % allowed[0] in err.fields.get("M", ""),
              "msql_set_domains refused: %s" % (err and err.fields))
        res, err = c.query("SELECT count(*) FROM msql_domains")
        check(rows_of(res) == [["1"]], "a refused change changes nothing: %s" % rows_of(res))
        for r in readers:
            r.terminate()
        c.terminate()
    finally:
        s.stop()


def workers(db):
    """P5 (docs/msqld-parallelism-design.md): msql_workers lists the threads,
    new connections spread over them by load, and --max-active makes a
    thread's statements beyond the cap wait for a place in arrival order."""
    bad = subprocess.run([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", "--max-active", "-1"], capture_output=True, text=True, timeout=30)
    check(bad.returncode == 2 and "--max-active -1" in bad.stderr, "--max-active refused: %s %r" % (bad.returncode, bad.stderr))
    if os.path.exists(db):
        os.remove(db)
    extra = os.environ.get("MSQLD_ARGS", "")
    threads = [] if "--threads" in extra else ["--threads", "4"]
    s = Server("--db", db, *threads)
    try:
        c = Client(s.port)
        others = [Client(s.port) for _ in range(8)]
        res, err = c.query("SELECT cpu, home, sessions, busy FROM msql_workers ORDER BY cpu")
        rows = rows_of(res)
        check(err is None and len(rows) == 4 and sum(r[1] == "t" for r in rows) == 1, "msql_workers: %s %s" % (rows, err and err.fields))
        counts = [int(r[2]) for r in rows]
        check(sum(counts) == 9 and max(counts) <= 4, "connections spread over the threads: %s" % counts)
        check(all(0.0 <= float(r[3]) <= 1.0 for r in rows), "busy fractions: %s" % rows)
        for o in others:
            o.terminate()
        c.terminate()
    finally:
        s.stop()

    # Admission: one thread, one statement at a time. A holds the writer in
    # its transaction (no place needed), B's INSERT has the place and waits
    # for the writer, C's SELECT waits for the place. (Its own --threads: in
    # msqld.protocol, not under MSQLD_ARGS'.)
    if "--threads" in extra:
        return
    os.remove(db)
    s = Server("--db", db, "--threads", "1", "--max-active", "1")
    try:
        a, b, c = Client(s.port), Client(s.port), Client(s.port)
        a.query("CREATE TABLE adm(k int)")
        a.query("BEGIN")
        a.query("INSERT INTO adm VALUES (1)")
        b.send(b"Q", b"INSERT INTO adm VALUES (2)\0")
        time.sleep(0.3)
        c.send(b"Q", b"SELECT count(*) FROM adm\0")
        time.sleep(0.3)
        res, err = a.query("SELECT running, queued FROM msql_workers")
        check(err is None and rows_of(res) == [["1", "1"]], "a statement waiting for a place: %s %s" % (rows_of(res), err and err.fields))
        a.query("COMMIT")
        rb, eb = b.results()
        rc, ec = c.results()
        check(eb is None and rb[-1][2] == "INSERT 0 1", "the statement with the place ran: %s %s" % (rb, eb and eb.fields))
        check(ec is None and rows_of(rc) == [["2"]], "the waiting statement ran after it, in order: %s %s" % (rows_of(rc), ec and ec.fields))
        res, err = a.query("SELECT running, queued FROM msql_workers")
        check(rows_of(res) == [["1", "0"]] or rows_of(res) == [["0", "0"]], "no statement waits after: %s" % rows_of(res))
        # P-R1: a statement waiting for a place is cancelled by CancelRequest
        # at once (it waited until the place came, up to the writer's holder's
        # lock_timeout).
        a.query("BEGIN")
        a.query("INSERT INTO adm VALUES (3)")
        b.send(b"Q", b"INSERT INTO adm VALUES (4)\0")
        time.sleep(0.3)
        c.send(b"Q", b"SELECT count(*) FROM adm\0")
        time.sleep(0.3)
        cancel = socket.create_connection(("127.0.0.1", s.port))
        cancel.sendall(struct.pack("!iiii", 16, 80877102, c.pid, c.key))
        cancel.close()
        t0 = time.time()
        c.sock.settimeout(5)
        try:
            rc, ec = c.results()
        except (socket.timeout, TimeoutError):
            rc, ec = None, None
        c.sock.settimeout(20)
        check(ec is not None and ec.code == "57014" and time.time() - t0 < 2,
              "a statement waiting for a place cancelled: %s %s after %.1f s" % (rc, ec and ec.fields, time.time() - t0))
        a.query("ROLLBACK")
        rb, eb = b.results()
        check(eb is None, "the statement with the place ran: %s" % (eb and eb.fields))
        if ec is None:
            c.results()
        for x in (a, b, c):
            x.terminate()
    finally:
        s.stop()


def rebalancing(db):
    """P5d (docs/msqld-parallelism-design.md): the reads of a busy thread's
    sessions run on the idlest thread (their sockets stay), they come back when
    it is no busier, and a session in a transaction is not moved (it runs on
    the home thread, P3.2)."""
    if os.path.exists(db):
        os.remove(db)
    extra = os.environ.get("MSQLD_ARGS", "")
    threads = [] if "--threads" in extra else ["--threads", "4"]
    rebalance = [] if "--rebalance" in extra else ["--rebalance", "true"]
    s = Server("--db", db, *threads, *rebalance)
    try:
        clients = [Client(s.port) for _ in range(12)]
        own = {}
        for i, c in enumerate(clients):
            res, err = c.query("SELECT msql_backend_thread()")
            own[i] = int(rows_of(res)[0][0])
        by_thread = {}
        for i, t in own.items():
            by_thread.setdefault(t, []).append(i)
        hot = max(by_thread, key=lambda t: len(by_thread[t]))
        heavy = by_thread[hot]
        check(len(heavy) >= 2, "sessions a thread: %s" % by_thread)
        done = threading.Event()
        ran = {i: set() for i in heavy}
        errors = []

        def load(i):
            c = clients[i]
            while not done.is_set():
                res, err = c.query("SELECT msql_backend_thread(), count(*) FROM generate_series(1, 300000)")
                if err is not None:
                    errors.append(err.fields)
                    return
                ran[i].add(int(rows_of(res)[0][0]))
                # A moved statement that fails after its start took a head
                # (P-R2: the head stayed, of the other thread).
                res, err = c.query("SELECT * FROM no_such_table")
                if err is None or err.code != "42P01":
                    errors.append(err and err.fields)
                    return

        ts = [threading.Thread(target=load, args=(i,)) for i in heavy]
        for t in ts:
            t.start()
        time.sleep(2.0)
        done.set()
        for t in ts:
            t.join(60)
        check(not errors, "rebalanced reads: %s" % errors[:2])
        moved = [i for i in heavy if ran[i] - {hot}]
        check(moved, "a busy thread's reads ran elsewhere: %s (thread %d)" % (ran, hot))
        res, err = clients[0].query("SELECT sum(moves) FROM msql_workers")
        check(err is None and int(rows_of(res)[0][0]) >= 1, "msql_workers.moves: %s" % rows_of(res))
        c = clients[heavy[0]]
        res, err = c.query("SELECT cpu FROM msql_workers WHERE home")
        home = int(rows_of(res)[0][0])
        c.query("BEGIN")
        seen = set()
        for _ in range(5):
            res, err = c.query("SELECT msql_backend_thread()")
            seen.add(int(rows_of(res)[0][0]))
        c.query("COMMIT")
        check(seen == {home}, "a transaction's statements on the home thread, never moved: %s, home %d" % (seen, home))
        # The load gone, its reads come back to its own thread.
        time.sleep(0.6)
        back = set()
        for _ in range(3):
            res, err = c.query("SELECT msql_backend_thread()")
            back.add(int(rows_of(res)[0][0]))
            time.sleep(0.15)
        check(hot in back, "reads back on the own thread when it is idle: %s, own %d" % (back, hot))
        # P-R2: a moved statement that opened no head (no table read) left the
        # head its start took on the other thread; the session's end let it go
        # on its own thread: abort. The moved sessions end, the server serves.
        for i in moved:
            clients[i].terminate()
        time.sleep(0.3)
        res, err = clients[0].query("SELECT 1") if 0 not in moved else Client(s.port).query("SELECT 1")
        check(err is None and rows_of(res) == [["1"]], "the server serves after moved sessions ended: %s" % (err and err.fields))
        for i, c in enumerate(clients):
            if i not in moved:
                c.terminate()
    finally:
        s.stop()


def client_gone(db):
    """P-R2: a statement whose client went away while it waited for the writer
    is cancelled (--client-check-interval, PostgreSQL's
    client_connection_check_interval): its session ends, its UPDATE does not run
    after the holder's transaction (thousands of such sessions queued)."""
    if os.path.exists(db):
        os.remove(db)
    s = Server("--db", db, "--client-check-interval", "200")
    try:
        a = Client(s.port)
        a.query("CREATE TABLE cg(k int PRIMARY KEY, v int)")
        a.query("INSERT INTO cg VALUES (1, 0)")
        a.query("BEGIN")
        a.query("UPDATE cg SET v = 1 WHERE k = 1")
        b = Client(s.port)
        b.send(b"Q", b"UPDATE cg SET v = 100 WHERE k = 1\0")
        time.sleep(0.3)
        b.sock.close()
        time.sleep(1.0)
        res, err = a.query("SELECT count(*) FROM pg_stat_activity")
        check(err is None and rows_of(res) == [["1"]], "the gone client's session ended: %s" % (rows_of(res) if res else err.fields))
        a.query("COMMIT")
        time.sleep(0.3)
        res, err = a.query("SELECT v FROM cg")
        check(rows_of(res) == [["1"]], "its UPDATE did not run: %s" % rows_of(res))
        a.terminate()
    finally:
        s.stop()


def ddl_beside_reads(db):
    """P-R3: reads on other threads beside a writer's DDL see a catalog and the
    rows of one commit: a dropped and created table (42P01 or its rows, never
    "Container ... is not found": a statement's start took a later catalog than
    its plan was bound to), columns added with a marker in one transaction."""
    if os.path.exists(db):
        os.remove(db)
    extra = os.environ.get("MSQLD_ARGS", "")
    threads = [] if "--threads" in extra else ["--threads", "4"]
    s = Server("--db", db, *threads)
    try:
        w = Client(s.port)
        w.query("CREATE TABLE e AS SELECT g FROM generate_series(1, 3) g")
        w.query("CREATE TABLE d(k int PRIMARY KEY, marker int)")
        w.query("INSERT INTO d VALUES (7, 0)")
        stop = threading.Event()
        altering = threading.Event()
        altering.set()
        bad = []
        reads = [0]

        def reader():
            x = Client(s.port)
            while not stop.is_set() and not bad:
                res, err = x.query("SELECT count(*) FROM e")
                if err is not None and err.code != "42P01":
                    bad.append(err.fields)
                elif err is None and rows_of(res) != [["3"]]:
                    bad.append(rows_of(res))
                if not altering.is_set():
                    reads[0] += 1
                    continue
                res, err = x.query("SELECT * FROM d WHERE k = 7")
                if err is not None:
                    bad.append(err.fields)
                else:
                    r = rows_of(res)[0]
                    if len(r) != 2 + int(r[1]):
                        bad.append(("columns", r))
                reads[0] += 1
            x.terminate()

        ts = [threading.Thread(target=reader) for _ in range(8)]
        for t in ts:
            t.start()
        i = 0
        for i in range(1, 41):
            w.query("DROP TABLE e")
            w.query("CREATE TABLE e AS SELECT g FROM generate_series(1, 3) g")
            w.query("BEGIN")
            w.query("ALTER TABLE d ADD COLUMN c%d int DEFAULT %d" % (i, i))
            w.query("UPDATE d SET marker = %d" % i)
            w.query("COMMIT")
        altering.clear()
        end = time.time() + 3.0
        while time.time() < end and not bad:
            i += 1
            w.query("DROP TABLE e")
            w.query("CREATE TABLE e AS SELECT g FROM generate_series(1, 3) g")
        stop.set()
        for t in ts:
            t.join(30)
        check(not bad, "reads beside DDL: %s" % bad[:2])
        check(reads[0] > 100 and i > 40, "reads %d, DDL rounds %d" % (reads[0], i))
        w.terminate()
    finally:
        s.stop()


def serial_equivalence(db):
    """docs/msqld-parallelism-design.md, Laws: a randomized workload over many
    threads (transfers, rollbacks, inserts, reads) equals its transactions run
    in their commit order on one thread; every read sees a committed state."""
    import random
    if os.path.exists(db):
        os.remove(db)
    extra = os.environ.get("MSQLD_ARGS", "")
    threads = [] if "--threads" in extra else ["--threads", "4"]
    s = Server("--db", db, *threads)
    try:
        c = Client(s.port)
        c.query("CREATE TABLE acct(id int PRIMARY KEY, bal int)")
        c.query("INSERT INTO acct SELECT g, 1000 FROM generate_series(1, 20) g")
        c.query("CREATE TABLE xfer(seq int PRIMARY KEY, a int, b int, x int)")
        done = threading.Event()
        errors = []

        def writer(w):
            rnd = random.Random(w)
            cl = Client(s.port)
            for i in range(60):
                a, b = rnd.sample(range(1, 21), 2)
                x = rnd.randint(1, 50)
                cl.query("BEGIN")
                for q in ("UPDATE acct SET bal = bal - %d WHERE id = %d" % (x, a),
                          "UPDATE acct SET bal = bal + %d WHERE id = %d" % (x, b),
                          "INSERT INTO xfer SELECT coalesce(max(seq), 0) + 1, %d, %d, %d FROM xfer" % (a, b, x)):
                    res, err = cl.query(q)
                    if err is not None:
                        errors.append("writer %d: %s" % (w, err.fields))
                        return
                res, err = cl.query("ROLLBACK" if rnd.random() < 0.2 else "COMMIT")
                if err is not None:
                    errors.append("writer %d commit: %s" % (w, err.fields))
                    return
            cl.terminate()

        def reader(r):
            cl = Client(s.port)
            last = -1
            while not done.is_set():
                res, err = cl.query("SELECT sum(bal), count(*), (SELECT count(*) FROM xfer) FROM acct")
                if err is not None:
                    errors.append("reader %d: %s" % (r, err.fields))
                    return
                total, n, logged = map(int, rows_of(res)[0])
                if total != 20000 or n != 20 or logged < last:
                    errors.append("reader %d: not a committed state: %s after %d" % (r, rows_of(res)[0], last))
                    return
                last = logged
            cl.terminate()

        ws = [threading.Thread(target=writer, args=(w,)) for w in range(6)]
        rs = [threading.Thread(target=reader, args=(r,)) for r in range(4)]
        for t in rs + ws:
            t.start()
        for t in ws:
            t.join(120)
        done.set()
        for t in rs:
            t.join(60)
        check(not errors, "serial equivalence: %s" % errors[:3])
        # The committed transfers in commit order (seq: max + 1 in the
        # transaction, one writer at a time)
        # on the initial balances give the final ones.
        res, err = c.query("SELECT a, b, x FROM xfer ORDER BY seq")
        bal = {i: 1000 for i in range(1, 21)}
        for a, b, x in rows_of(res):
            bal[int(a)] -= int(x)
            bal[int(b)] += int(x)
        res, err = c.query("SELECT id, bal FROM acct ORDER BY id")
        final = {int(i): int(v) for i, v in rows_of(res)}
        check(final == bal, "the final state is the serial run's: %s vs %s" % (final, bal))
        res, err = c.query("SELECT count(*) FROM xfer")
        n = int(rows_of(res)[0][0])
        check(150 <= n <= 360, "committed transfers: %d of 360 (a fifth rolled back)" % n)
        c.terminate()
    finally:
        s.stop()


def backend_signals(db):
    """P-R10: pg_sleep waits without holding its thread (a cancel and
    statement_timeout end it); pg_cancel_backend cancels another session's
    statement on any thread, its own with 57014; pg_terminate_backend ends a
    session idle, in a transaction (rolled back), running or waiting for the
    writer with PostgreSQL's FATAL 57P01, and waits for its end with a timeout."""
    if os.path.exists(db):
        os.remove(db)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--db", db, *threads)
    def frames(c):
        c.sock.settimeout(5)
        data = b""
        while True:
            try:
                x = c.sock.recv(65536)
            except OSError:
                return data
            if not x:
                return data
            data += x
    fatal = b"C57P01\0Mterminating connection due to administrator command\0"
    try:
        a, b = Client(s.port), Client(s.port)
        t0 = time.time()
        a.send(b"Q", b"SELECT pg_sleep(0.5)\0")
        res, err = b.query("SELECT 1")
        check(err is None and time.time() - t0 < 0.4, "a session runs beside another's pg_sleep: %.2f s" % (time.time() - t0))
        res, err = a.results()
        check(err is None and rows_of(res) == [[""]] and time.time() - t0 >= 0.5, "pg_sleep's void after its time")
        res, err = a.query("SELECT pg_sleep(NULL), pg_sleep(-1)")
        check(err is None and rows_of(res) == [[None, ""]], "pg_sleep(NULL), pg_sleep(-1): %s" % rows_of(res))
        a.query("SET statement_timeout = 100")
        res, err = a.query("SELECT pg_sleep(10)")
        check(err is not None and err.code == "57014", "statement_timeout ends pg_sleep: %s" % (err and err.fields))
        a.query("SET statement_timeout = 0")

        a.send(b"Q", b"SELECT pg_sleep(10)\0")
        time.sleep(0.1)
        res, err = b.query("SELECT pg_cancel_backend(%d)" % a.pid)
        check(err is None and rows_of(res) == [["t"]], "pg_cancel_backend: %s" % (rows_of(res) if res else err.fields))
        res, err = a.results()
        check(err is not None and err.code == "57014" and err.fields.get("M") == "canceling statement due to user request",
              "the cancelled statement's error: %s" % (err and err.fields))
        res, err = a.query("SELECT pg_cancel_backend(pg_backend_pid())")
        check(err is not None and err.code == "57014", "pg_cancel_backend of its own session: %s" % (err and err.fields))
        res, err = a.query("SELECT 1")
        check(err is None, "the session goes on after a cancel")
        res, err = b.query("SELECT pg_cancel_backend(999999), pg_terminate_backend(999999)")
        check(err is None and rows_of(res) == [["f", "f"]] and b.notices[-1].get("M") == "PID 999999 is not a PostgreSQL backend process",
              "an unknown pid: false and a WARNING: %s %s" % (rows_of(res) if res else err.fields, b.notices[-1:]))
        res, err = b.query("SELECT pg_terminate_backend(%d, -1)" % a.pid)
        check(err is not None and err.code == "22023", "a negative timeout: %s" % (err and err.fields))

        a.query("CREATE TABLE ts(x int)")
        for kind in ("idle", "transaction", "running", "waiting", "self"):
            c = Client(s.port)
            h = None
            if kind == "transaction":
                c.query("BEGIN")
                c.query("INSERT INTO ts VALUES (1)")
            elif kind == "running":
                c.send(b"Q", b"SELECT count(*) FROM generate_series(1, 300000000)\0")
                time.sleep(0.1)
            elif kind == "waiting":
                h = Client(s.port)
                h.query("BEGIN")
                h.query("INSERT INTO ts VALUES (2)")
                c.send(b"Q", b"INSERT INTO ts VALUES (3)\0")
                time.sleep(0.2)
            if kind == "self":
                c.send(b"Q", b"SELECT pg_terminate_backend(pg_backend_pid())\0")
            else:
                t0 = time.time()
                res, err = b.query("SELECT pg_terminate_backend(%d, 5000)" % c.pid)
                check(err is None and rows_of(res) == [["t"]] and time.time() - t0 < 2,
                      "pg_terminate_backend of a session %s: %s" % (kind, rows_of(res) if res else err.fields))
            data = frames(c)
            check(fatal in data and data.rstrip(b"\0").endswith(b"administrator command"),
                  "a session %s terminated gets the FATAL: %r" % (kind, data[-80:]))
            if h is not None:
                h.query("COMMIT")
                h.terminate()
        res, err = b.query("SELECT array_agg(x ORDER BY x) FROM ts")
        check(rows_of(res) == [["{2}"]], "a terminated session's transaction and waiting INSERT not kept: %s" % rows_of(res))
        res, err = b.query("SELECT count(*) FROM pg_stat_activity")
        check(rows_of(res) == [["2"]], "terminated sessions gone: %s" % rows_of(res))
        a.terminate()
        b.terminate()
    finally:
        s.stop()


def sequences_across_threads(db):
    """Series 6 S-R4 (docs/snapshot-state-review.md): a sequence's state is the
    snapshot's, nextval writes: sessions of every thread take values by the
    simple and the extended protocol, a view, PREPARE/EXECUTE; none twice, a
    rollback gives them back, kill -9 loses no committed one."""
    if os.path.exists(db):
        os.remove(db)
    extra = os.environ.get("MSQLD_ARGS", "")
    threads = [] if "--threads" in extra else ["--threads", "4"]
    s = Server("--db", db, *threads)
    got = []
    try:
        c = Client(s.port)
        c.query("CREATE SEQUENCE s")
        c.query("CREATE TABLE k(id bigint PRIMARY KEY DEFAULT nextval('s'), v int)")
        cs = [Client(s.port) for _ in range(8)]
        for i, x in enumerate(cs):
            res, err = x.query("SELECT nextval('s')")
            check(err is None, "simple nextval on a session's thread: %s" % (err and err.fields))
            got += [int(r[0]) for r in rows_of(res)]
            x.parse("SELECT nextval('s'), $1::int", name="nx")
            for k in range(3):
                x.bind(params=(k,), name="nx")
                x.execute()
            res, err = x.sync()
            check(err is None, "extended nextval on a session's thread: %s" % (err and err.fields))
            for r in res:
                if r[1]:
                    got += [int(row[0].decode()) for row in r[1]]
            x.parse("SELECT nextval('s')")
            x.bind()
            x.execute()
            res, err = x.sync()
            check(err is None, "extended nextval on a session's thread: %s" % (err and err.fields))
            for r in res:
                if r[1]:
                    got += [int(row[0].decode()) for row in r[1]]
            res, err = x.query("PREPARE p AS SELECT nextval('s'); EXECUTE p")
            check(err is None, "EXECUTE of nextval: %s" % (err and err.fields))
            got += [int(r[0]) for r in rows_of(res)]
            res, err = x.query("INSERT INTO k(v) VALUES (%d) RETURNING id" % i)
            check(err is None, "a serial-like default: %s" % (err and err.fields))
            got += [int(r[0]) for r in rows_of(res)]
        c.query("CREATE VIEW nv AS SELECT nextval('s') AS n")
        for x in cs:
            res, err = x.query("SELECT n FROM nv")
            check(err is None, "a view's nextval on a session's thread: %s" % (err and err.fields))
            got += [int(r[0]) for r in rows_of(res)]
        check(len(got) == 8 * 8 and len(set(got)) == len(got), "values once each: %d of %d %s" % (len(set(got)), len(got), sorted(got)))
        check(sorted(got) == list(range(1, len(got) + 1)), "no gaps: %s" % sorted(got))
        x = cs[3]
        x.query("BEGIN")
        res, err = x.query("SELECT nextval('s')")
        taken = int(rows_of(res)[0][0])
        x.query("ROLLBACK")
        res, err = cs[5].query("SELECT nextval('s')")
        check(rows_of(res) == [[str(taken)]], "a rolled-back value given again: %s %s" % (rows_of(res), taken))
        got.append(taken)
        for x in cs:
            x.terminate()
    finally:
        s.p.kill()
        s.p.wait()
    s = Server("--db", db, *threads)
    try:
        c = Client(s.port)
        res, err = c.query("SELECT nextval('s')")
        check(err is None and int(rows_of(res)[0][0]) == max(got) + 1, "after kill -9: %s, committed up to %d" % (rows_of(res), max(got)))
        c.terminate()
    finally:
        s.stop()


def sequences_wait_writer(db):
    """Series 6 S-R5: nextval waits for the writer another session's
    transaction holds (W): lock_timeout (55P03), statement_timeout (57014),
    pg_cancel_backend (57014) end the wait; the holder's commit lets it go on
    with the value after the holder's."""
    if os.path.exists(db):
        os.remove(db)

    def waiting(c, pid):
        # b's nextval running (waiting for the writer), not a fixed sleep (a
        # cancel before it began cancelled nothing).
        for _ in range(500):
            res, err = c.query("SELECT state, query FROM pg_stat_activity WHERE pid = %s" % pid)
            r = rows_of(res)
            if r and r[0][0] == "active" and "nextval" in r[0][1]:
                return
            time.sleep(0.01)
        check(False, "b's nextval seen running: %s" % rows_of(res))
    s = Server("--db", db)
    try:
        a, b, c = Client(s.port), Client(s.port), Client(s.port)
        a.query("CREATE SEQUENCE w")
        a.query("BEGIN")
        res, err = a.query("SELECT nextval('w')")
        check(rows_of(res) == [["1"]], "holder's value: %s" % rows_of(res))
        b.query("SET lock_timeout = 100")
        t0 = time.time()
        res, err = b.query("SELECT nextval('w')")
        check(err is not None and err.fields.get("C") == "55P03" and time.time() - t0 < 5, "lock_timeout: %s" % (err and err.fields))
        b.query("SET lock_timeout = 0")
        b.query("SET statement_timeout = 150")
        res, err = b.query("SELECT nextval('w')")
        check(err is not None and err.fields.get("C") == "57014", "statement_timeout: %s" % (err and err.fields))
        b.query("SET statement_timeout = 0")
        res, err = b.query("SELECT pg_backend_pid()")
        pid = rows_of(res)[0][0]
        out = {}
        th = threading.Thread(target=lambda: out.update(r=b.query("SELECT nextval('w')")))
        th.start()
        waiting(c, pid)
        res, err = c.query("SELECT pg_cancel_backend(%s)" % pid)
        th.join(10)
        check(not th.is_alive() and out["r"][1] is not None and out["r"][1].fields.get("C") == "57014", "cancelled wait: %s" % (out.get("r") and out["r"][1] and out["r"][1].fields))
        th = threading.Thread(target=lambda: out.update(r=b.query("SELECT nextval('w')")))
        th.start()
        waiting(c, pid)
        check(th.is_alive(), "nextval waits for the holder")
        a.query("COMMIT")
        th.join(10)
        check(not th.is_alive() and rows_of(out["r"][0]) == [["2"]], "after the holder's commit: %s" % (out.get("r"),))
        for x in (a, b, c):
            x.terminate()
    finally:
        s.stop()


def many_databases(data):
    """docs/msqld-databases-design.md: msqld --data DIR serves the directory's
    databases, a client naming one at its startup; CREATE, DROP (FORCE), ALTER
    DATABASE RENAME, TEMPLATE; pg_database, pg_stat_activity of all of them,
    NOTIFY within one, a cancel across; their OIDs distinct after a restart
    and a file copied in."""
    shutil.rmtree(data, ignore_errors=True)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, *threads)
    fatal = b"C57P01\0Mterminating connection due to administrator command\0"
    try:
        # CL4: and the cluster's system database (global/).
        check(sorted(os.listdir(data)) == ["global", "postgres.mdb"], "a new directory gets postgres: %s" % os.listdir(data))
        try:
            Client(s.port)
            check(False, "an unknown database refused")
        except PgError as e:
            check(e.code == "3D000" and e.fields.get("M") == 'database "db" does not exist', "FATAL 3D000: %s" % e.fields)
        # No database given: the user's name (PostgreSQL's).
        p = Client(s.port, user="postgres", params={"database": ""})
        res, err = p.query("SELECT current_database()")
        check(rows_of(res) == [["postgres"]], "the user's name as the database: %s" % rows_of(res))
        res, err = p.query("CREATE DATABASE a")
        check(err is None and res[-1][2] == "CREATE DATABASE", "CREATE DATABASE: %s" % (err and err.fields))
        res, err = p.query("CREATE DATABASE a")
        check(err is not None and err.code == "42P04" and err.fields.get("M") == 'database "a" already exists', "42P04: %s" % (err and err.fields))
        res, err = p.query("CREATE DATABASE b WITH OWNER = postgres ENCODING 'UTF8' TEMPLATE template0 CONNECTION LIMIT -1")
        check(err is None, "options taken: %s" % (err and err.fields))
        for sql in ("BEGIN; CREATE DATABASE z", "SELECT 1; CREATE DATABASE z"):
            res, err = p.query(sql)
            check(err is not None and err.code == "25001" and err.fields.get("M") == "CREATE DATABASE cannot run inside a transaction block",
                  "%s: 25001: %s" % (sql, err and err.fields))
            p.query("ROLLBACK")
        res, err = p.query("CREATE DATABASE z ENCODING 'LATIN1'")
        check(err is not None and err.code == "0A000", "another encoding refused: %s" % (err and err.fields))
        res, err = p.query('CREATE DATABASE "My DB"')
        check(err is None and os.path.exists(os.path.join(data, "My%20DB.mdb")), "a name as a file's: %s" % os.listdir(data))

        # L1: each its own tables; current_database() its own.
        a, b = Client(s.port, params={"database": "a"}), Client(s.port, params={"database": "b"})
        a.query("CREATE TABLE t(x int)")
        a.query("INSERT INTO t VALUES (1), (2)")
        b.query("CREATE TABLE t(x int)")
        b.query("INSERT INTO t VALUES (10)")
        res, err = a.query("SELECT current_database(), sum(x) FROM t")
        check(rows_of(res) == [["a", "3"]], "database a's table: %s" % rows_of(res))
        res, err = b.query("SELECT current_database(), sum(x) FROM t")
        check(rows_of(res) == [["b", "10"]], "database b's table: %s" % rows_of(res))
        # D5: pg_database lists them all, OIDs distinct; pg_stat_activity
        # every database's sessions, datid its database's OID.
        res, err = a.query("SELECT datname, oid FROM pg_database ORDER BY datname")
        names = [r[0] for r in rows_of(res)]
        oids = {r[0]: r[1] for r in rows_of(res)}
        check(names == ["My DB", "a", "b", "postgres"] and len(set(oids.values())) == 4 and oids["postgres"] == "5",
              "pg_database: %s" % rows_of(res))
        res, err = b.query("SELECT a.datname, a.datid = d.oid FROM pg_stat_activity a JOIN pg_database d ON d.datname = a.datname "
                           "WHERE a.pid IN (%d, %d, %d) ORDER BY 1" % (a.pid, b.pid, p.pid))
        check(rows_of(res) == [["a", "t"], ["b", "t"], ["postgres", "t"]], "pg_stat_activity of every database: %s" % rows_of(res))
        # The databases' homes on two threads: their writers apart.
        res, err = a.query("SELECT count(*) FROM msql_workers WHERE home")
        check(rows_of(res) == [["4"]], "four databases, four homes over four threads: %s" % rows_of(res))
        # NOTIFY reaches its database's listeners only.
        a2 = Client(s.port, params={"database": "a"})
        a2.query("LISTEN ch")
        b.query("LISTEN ch")
        a.query("NOTIFY ch, 'in a'")
        got = [(n[1], n[2]) for n in a2.wait_notifications()]
        check(got == [("ch", "in a")], "a listener of a notified: %s" % got)
        check(b.wait_notifications(0.3) == [], "b's listener not: %s" % b.notifications)
        # A cancel and a terminate across databases.
        b.send(b"Q", b"SELECT pg_sleep(10)\0")
        time.sleep(0.1)
        res, err = a.query("SELECT pg_cancel_backend(%d)" % b.pid)
        check(rows_of(res) == [["t"]], "pg_cancel_backend of another database's session: %s" % (rows_of(res) if res else err.fields))
        res, err = b.results()
        check(err is not None and err.code == "57014", "its statement cancelled: %s" % (err and err.fields))

        # DROP: not the session's own, not with sessions; FORCE ends them.
        res, err = a.query("DROP DATABASE a")
        check(err is not None and err.code == "55006" and err.fields.get("M") == "cannot drop the currently open database", "own: %s" % (err and err.fields))
        res, err = a.query("DROP DATABASE b")
        check(err is not None and err.code == "55006" and err.fields.get("M") == 'database "b" is being accessed by other users'
              and err.fields.get("D") == "There is 1 other session using the database.", "with a session: %s" % (err and err.fields))
        res, err = a.query("DROP DATABASE b WITH (FORCE)")
        check(err is None, "FORCE: %s" % (err and err.fields))
        b.sock.settimeout(5)
        data_b = b""
        try:
            while True:
                x = b.sock.recv(65536)
                if not x:
                    break
                data_b += x
        except OSError:
            pass
        check(fatal in data_b, "its session gets the FATAL: %r" % data_b[-80:])
        check(not os.path.exists(os.path.join(data, "b.mdb")), "its file removed: %s" % os.listdir(data))
        res, err = a.query("DROP DATABASE IF EXISTS b")
        check(err is None and a.notices and a.notices[-1].get("M") == 'database "b" does not exist, skipping', "IF EXISTS: %s" % a.notices)
        res, err = a.query("DROP DATABASE b")
        check(err is not None and err.code == "3D000", "3D000: %s" % (err and err.fields))
        try:
            Client(s.port, params={"database": "b"})
            check(False, "a dropped database refused")
        except PgError as e:
            check(e.code == "3D000", "a dropped database's connection: %s" % e.fields)

        # RENAME: not the session's own, not with sessions.
        res, err = a.query("ALTER DATABASE a RENAME TO c")
        check(err is not None and err.code == "0A000" and err.fields.get("M") == "current database cannot be renamed", "own: %s" % (err and err.fields))
        a2.terminate()
        a.terminate()
        res, err = p.query("ALTER DATABASE a RENAME TO \"My DB\"")
        check(err is not None and err.code == "42P04", "onto another: %s" % (err and err.fields))
        res, err = p.query("ALTER DATABASE a RENAME TO c")
        check(err is None and os.path.exists(os.path.join(data, "c.mdb")) and not os.path.exists(os.path.join(data, "a.mdb")),
              "renamed: %s %s" % (err and err.fields, os.listdir(data)))
        # TEMPLATE: a copy of its last commit, its own OID; not while another session is on it.
        c = Client(s.port, params={"database": "c"})
        res, err = p.query("CREATE DATABASE d TEMPLATE c")
        check(err is not None and err.code == "55006" and err.fields.get("M") == 'source database "c" is being accessed by other users',
              "a template with a session: %s" % (err and err.fields))
        c.terminate()
        time.sleep(0.1)
        res, err = p.query("CREATE DATABASE d TEMPLATE c")
        check(err is None, "TEMPLATE c: %s" % (err and err.fields))
        d = Client(s.port, params={"database": "d"})
        res, err = d.query("SELECT current_database(), sum(x) FROM t")
        check(rows_of(res) == [["d", "3"]], "the template's tables copied: %s" % rows_of(res))
        d.query("INSERT INTO t VALUES (100)")
        d.terminate()
        res, err = p.query("SELECT count(DISTINCT oid), count(*) FROM pg_database")
        check(rows_of(res) == [["4", "4"]], "distinct OIDs after a copy: %s" % rows_of(res))
        res, err = p.query("CREATE DATABASE e TEMPLATE nope")
        check(err is not None and err.code == "3D000" and err.fields.get("M") == 'template database "nope" does not exist', "%s" % (err and err.fields))
        res, err = p.query("SELECT oid FROM pg_database WHERE datname = 'c'")
        oid_c = rows_of(res)[0][0]
        p.terminate()
    finally:
        s.stop()

    # A restart: the same databases and OIDs; a file copied in gets an OID of its own.
    shutil.copy(os.path.join(data, "c.mdb"), os.path.join(data, "zz.mdb"))
    s = Server("--data", data, *threads)
    try:
        p = Client(s.port, params={"database": "c"})
        res, err = p.query("SELECT oid FROM pg_database WHERE datname = 'c'")
        check(rows_of(res) == [[oid_c]], "c's OID kept: %s %s" % (rows_of(res), oid_c))
        res, err = p.query("SELECT count(DISTINCT oid), count(*) FROM pg_database")
        check(rows_of(res) == [["5", "5"]], "a copied file's OID given anew: %s" % rows_of(res))
        res, err = p.query("SELECT sum(x) FROM t")
        check(rows_of(res) == [["3"]], "c's rows kept: %s" % rows_of(res))
        z = Client(s.port, params={"database": "zz"})
        res, err = z.query("SELECT current_database(), sum(x) FROM t")
        check(rows_of(res) == [["zz", "3"]], "the copied file served: %s" % rows_of(res))
        z.terminate()
        p.terminate()
    finally:
        s.stop()
    check("had the OID" in s.err, "a new OID said on stderr: %s" % s.err)


def review_a1(data):
    """Series 7 A-R1 (docs/recent-features-review.md): a startup's database and
    user names cut to 63 bytes, as PostgreSQL's (the lexer cut the name at its
    CREATE); CREATE, DROP (FORCE), RENAME, TEMPLATE from three sessions while
    six connect, write and read the databases on four threads: no error but
    the statements' own, the databases served are the files, msqld stops
    clean (were: a reader's context of one store dangled when another's was
    opened on its thread, 54001 from another fiber's stack top, a cross-thread
    wake of a lock's waiters, stores closed before other threads' readers)."""
    shutil.rmtree(data, ignore_errors=True)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, *threads)
    try:
        p = Client(s.port, user="postgres", params={"database": "postgres"})
        p.query("CREATE DATABASE " + "x" * 70)
        c = Client(s.port, params={"database": "x" * 70})
        res, err = c.query("SELECT current_database()")
        check(rows_of(res) == [["x" * 63]], "a long startup name cut as the CREATE's: %s" % rows_of(res))
        c.terminate()
        p.terminate()
        errors = []
        names = ["d%d" % i for i in range(4)]
        stop = time.time() + 6
        def ddl(k):
            rnd = random.Random(k)
            c = Client(s.port, user="postgres", params={"database": "postgres"})
            while time.time() < stop:
                n, m = rnd.choice(names), rnd.choice(names)
                sql = rnd.choice(["CREATE DATABASE %s" % n, "DROP DATABASE IF EXISTS %s WITH (FORCE)" % n, "DROP DATABASE %s" % n,
                                  "ALTER DATABASE %s RENAME TO %s" % (n, m), "CREATE DATABASE %s TEMPLATE %s" % (n, m)])
                res, err = c.query(sql)
                if err and err.code not in ("42P04", "3D000", "55006"):
                    errors.append((sql, err.fields))
            c.terminate()
        def user(k):
            rnd = random.Random(100 + k)
            while time.time() < stop:
                try:
                    c = Client(s.port, params={"database": rnd.choice(names)})
                except PgError as e:
                    if e.code != "3D000":
                        errors.append(("connect", e.fields))
                    continue
                try:
                    for i in range(rnd.randint(1, 20)):
                        res, err = c.query(rnd.choice(["CREATE TABLE IF NOT EXISTS t(x int)", "INSERT INTO t VALUES (1)",
                                                       "SELECT count(*) FROM t", "SELECT datname FROM pg_database",
                                                       "SELECT count(*) FROM pg_stat_activity", "BEGIN", "COMMIT"]))
                        if err and err.code not in ("42P01", "25P02", "40001", "55P03"):
                            errors.append(("session", err.fields))
                    c.terminate()
                except (EOFError, OSError):
                    pass   # ended by a FORCE
        ts = [threading.Thread(target=ddl, args=(i,)) for i in range(3)] + [threading.Thread(target=user, args=(i,)) for i in range(6)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        check(errors == [], "no errors but the statements' own: %s" % errors[:5])
        p = Client(s.port, user="postgres", params={"database": "postgres"})
        res, err = p.query("SELECT datname FROM pg_database ORDER BY 1")
        served = sorted(r[0] for r in rows_of(res))
        p.terminate()
        files = sorted(f[:-4] for f in os.listdir(data) if f.endswith(".mdb"))
        check(served == files and all(f.endswith(".mdb") or f == "global" for f in os.listdir(data)), "served %s, files %s" % (served, os.listdir(data)))
    finally:
        s.stop()
    check(s.err == "", "a clean stop: %s" % s.err[-500:])


def review_a2(data):
    """Series 7 A-R2: databases in memory stores under --data, on four threads:
    sessions of any thread write two of them at once (were: a session placed
    off its database's home ran its statement there and took the lock from
    another scheduler: abort), a TEMPLATE copy, a checkpoint each on its
    home, a RENAME and a DROP with changes not yet written, then kill -9."""
    shutil.rmtree(data, ignore_errors=True)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, "--store", "memory", "--checkpoint-interval", "1000", *threads)
    try:
        p = Client(s.port, user="postgres", params={"database": "postgres"})
        p.query("CREATE DATABASE m1")
        p.query("CREATE DATABASE m2")
        for db in ("m1", "m2"):
            c = Client(s.port, params={"database": db})
            c.query("CREATE TABLE t(x int)")
            c.terminate()
        errors = []
        def writer(db, k):
            try:
                c = Client(s.port, params={"database": db})
                for i in range(30):
                    res, err = c.query("INSERT INTO t VALUES (%d)" % i)
                    if err:
                        errors.append(err.fields)
                c.terminate()
            except Exception as e:
                errors.append(repr(e))
        ts = [threading.Thread(target=writer, args=(db, k)) for db in ("m1", "m2") for k in range(4)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        check(errors == [], "writers of two memory databases on four threads: %s" % errors[:3])
        res, err = p.query("CREATE DATABASE m3 TEMPLATE m1")
        check(err is None, "a memory database's copy: %s" % (err and err.fields))
        c = Client(s.port, params={"database": "m3"})
        res, err = c.query("SELECT count(*) FROM t")
        check(rows_of(res) == [["120"]], "the copy's rows: %s" % rows_of(res))
        c.terminate()
        res, err = p.query("ALTER DATABASE m1 RENAME TO r1")
        check(err is None, "RENAME: %s" % (err and err.fields))
        res, err = p.query("DROP DATABASE m2")
        check(err is None and not os.path.exists(os.path.join(data, "m2.mdb")), "DROP: %s" % (err and err.fields))
        p.terminate()
    finally:
        s.p.kill()
        s.p.wait()
    # The renamed database's commits were written at its close.
    s = Server("--data", data)
    try:
        c = Client(s.port, params={"database": "r1"})
        res, err = c.query("SELECT count(*) FROM t")
        check(rows_of(res) == [["120"]], "a renamed memory database's rows after kill -9: %s" % (rows_of(res) if res else err.fields))
        c.terminate()
    finally:
        s.stop()


def review_a3(data):
    """Series 7 A-R3: an identity column and a serial written by sessions of
    four threads, with rolled back transactions between; then kill -9 and the
    next values after the restart: every value once, none given again."""
    shutil.rmtree(data, ignore_errors=True)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, *threads)
    try:
        c = Client(s.port, params={"database": "postgres"})
        c.query("CREATE TABLE t(a bigint GENERATED ALWAYS AS IDENTITY PRIMARY KEY, w int)")
        c.query("CREATE TABLE u(a serial PRIMARY KEY, w int)")
        c.terminate()
        errors = []
        def writer(k):
            try:
                c = Client(s.port, params={"database": "postgres"})
                for i in range(40):
                    for q in ("BEGIN", "INSERT INTO t(w) VALUES (%d), (%d)" % (k, k), "INSERT INTO u(w) VALUES (%d)" % k, "COMMIT",
                              "BEGIN", "INSERT INTO t(w) VALUES (-1)", "ROLLBACK"):
                        res, err = c.query(q)
                        if err:
                            errors.append(err.fields)
                c.terminate()
            except Exception as e:
                errors.append(repr(e))
        ts = [threading.Thread(target=writer, args=(k,)) for k in range(8)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        check(errors == [], "identity writers: %s" % errors[:3])
        c = Client(s.port, params={"database": "postgres"})
        res, err = c.query("SELECT count(*), count(DISTINCT a), max(a) FROM t")
        check(rows_of(res) == [["640", "640", "640"]], "identity values: %s" % rows_of(res))
        res, err = c.query("SELECT count(*), count(DISTINCT a), max(a) FROM u")
        check(rows_of(res) == [["320", "320", "320"]], "serial values: %s" % rows_of(res))
        c.terminate()
    finally:
        s.p.kill()
        s.p.wait()
    s = Server("--data", data)
    try:
        c = Client(s.port, params={"database": "postgres"})
        res, err = c.query("INSERT INTO t(w) VALUES (0) RETURNING a")
        check(rows_of(res) == [["641"]], "the identity's next value after kill -9: %s" % (rows_of(res) if res else err.fields))
        res, err = c.query("INSERT INTO u(w) VALUES (0) RETURNING a")
        check(rows_of(res) == [["321"]], "the serial's next value after kill -9: %s" % (rows_of(res) if res else err.fields))
        c.terminate()
    finally:
        s.stop()


def review_a4(data):
    """Series 7 A-R4: sessions of several databases on four threads: a
    channel's notifications stay in their database (in each sender's order,
    a transaction's duplicates folded, a rolled back one's dropped);
    pg_stat_activity shows every database's sessions; a session of one
    database cancels and terminates another database's."""
    shutil.rmtree(data, ignore_errors=True)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, *threads)
    try:
        p = Client(s.port, params={"database": "postgres"})
        dbs = ["d%d" % i for i in range(3)]
        for d in dbs:
            p.query("CREATE DATABASE " + d)
        ls = {d: Client(s.port, params={"database": d}) for d in dbs}
        for c in ls.values():
            c.query("LISTEN ch")
        errors = []
        def sender(d, k):
            try:
                c = Client(s.port, params={"database": d})
                for i in range(30):
                    q = "NOTIFY ch, '%s:%d:%d'" % (d, k, i)
                    if i % 3 == 0:
                        q = "BEGIN; NOTIFY ch, '%s:%d:%d'; NOTIFY ch, '%s:%d:%d'; COMMIT" % (d, k, i, d, k, i)
                    if i % 7 == 0:
                        q = "BEGIN; NOTIFY ch, 'rolled back'; ROLLBACK"
                    res, err = c.query(q)
                    if err:
                        errors.append(err.fields)
                c.terminate()
            except Exception as e:
                errors.append(repr(e))
        ts = [threading.Thread(target=sender, args=(d, k)) for d in dbs for k in range(3)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        check(errors == [], "notifiers: %s" % errors[:3])
        time.sleep(0.3)
        for d, c in ls.items():
            got = [n[2] for n in c.wait_notifications(1.0)]
            per = {}
            for g in got:
                db, k, i = g.split(":") if g.count(":") == 2 else ("?", "?", "-1")
                check(db == d, "a notification of %s heard in %s: %s" % (db, d, g))
                per.setdefault(k, []).append(int(i))
            check(all(v == sorted(v) and len(v) == 25 for v in per.values()) and len(per) == 3,
                  "%s's notifications, per sender: %s" % (d, {k: len(v) for k, v in per.items()}))
        res, err = p.query("SELECT datname, count(*) FROM pg_stat_activity WHERE datname <> 'postgres' GROUP BY 1 ORDER BY 1")
        check(rows_of(res) == [[d, "1"] for d in dbs], "pg_stat_activity's databases: %s" % rows_of(res))
        # A-R15: pg_stat_database's sessions of each database.
        res, err = p.query("SELECT datid, datname, numbackends, xact_commit FROM pg_stat_database ORDER BY datid")
        check(rows_of(res) == [["0", None, "0", None], ["5", "postgres", "1", None]] + [[str(16384 + i), d, "1", None] for i, d in enumerate(dbs)],
              "pg_stat_database: %s" % rows_of(res))
        a = Client(s.port, params={"database": "d0"})
        res, err = ls["d1"].query("SELECT pg_backend_pid()")
        pid = rows_of(res)[0][0]
        out = {}
        def slow():
            out["r"] = ls["d1"].query("SELECT pg_sleep(5)")
        t = threading.Thread(target=slow)
        t.start()
        time.sleep(0.5)
        res, err = a.query("SELECT pg_cancel_backend(%s)" % pid)
        t.join()
        check(rows_of(res) == [["t"]] and out["r"][1] and out["r"][1].fields.get("C") == "57014",
              "another database's statement cancelled: %s" % (out["r"][1] and out["r"][1].fields))
        res, err = a.query("SELECT pg_terminate_backend(%s)" % pid)
        check(rows_of(res) == [["t"]], "another database's session terminated: %s" % (err and err.fields))
        try:
            ls["d1"].query("SELECT 1")
            check(False, "a terminated session still answers")
        except (EOFError, PgError, OSError):
            pass
        a.terminate()
        p.terminate()
    finally:
        s.stop()
    check(s.err == "", "msqld's stderr: %r" % s.err)


def review_a5(data):
    """Series 7 A-R5: startup packets: a name of invalid UTF-8 is refused
    (was taken, and reached the catalog as a table's owner); a parameter
    given twice is its last value (PostgreSQL's); 300 mutated and cut
    startups leave the server serving."""
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data)
    def startup(params):
        body = struct.pack("!I", 196608) + b"".join(k + b"\0" + v + b"\0" for k, v in params) + b"\0"
        return struct.pack("!I", len(body) + 4) + body
    def send(raw, wait=0.3):
        sock = socket.create_connection(("127.0.0.1", s.port))
        sock.settimeout(wait)
        out = b""
        try:
            sock.sendall(raw)
            while True:
                b = sock.recv(65536)
                if not b:
                    break
                out += b
        except (socket.timeout, ConnectionResetError, BrokenPipeError):
            pass
        finally:
            sock.close()
        return out
    try:
        for params in ([(b"user", b"\xc3"), (b"database", b"postgres")], [(b"user", b"postgres"), (b"database", b"\xff\xfe")],
                       [(b"user", b"postgres"), (b"database", b"postgres"), (b"search_path", b"\xe2\x82")]):
            out = send(startup(params))
            check(b"C22021\0" in out, "a startup's invalid UTF-8 %r: %r" % (params, out[:80]))
        out = send(startup([(b"user", b"postgres"), (b"database", b"postgres"), (b"application_name", b"\xff")]))
        check(b"application_name\0\\xff\0" in out, "application_name's bytes kept as \\xNN: %r" % out[:80])
        out = send(startup([(b"user", b"postgres"), (b"database", b"nope"), (b"database", b"postgres")]))
        check(out.startswith(b"R"), "a database given twice: the last: %r" % out[:80])
        rnd = random.Random(7)
        base = startup([(b"user", b"postgres"), (b"database", b"postgres"), (b"application_name", b"x")])
        for i in range(200):
            b = bytearray(base)
            for _ in range(rnd.randint(1, 4)):
                b[rnd.randrange(len(b))] = rnd.randrange(256)
            send(bytes(b), 0.05)
        for i in range(100):
            send(base[:rnd.randrange(len(base))], 0.02)
        c = Client(s.port, params={"database": "postgres"})
        res, err = c.query("SELECT count(*) FROM pg_stat_activity")
        check(rows_of(res) == [["1"]], "serving after the fuzz: %s" % rows_of(res))
        # A DROP waits up to 5 s for the database's sessions to end
        # (PostgreSQL's CountOtherDBBackends; were refused at once).
        c.query("CREATE DATABASE w")
        u = Client(s.port, params={"database": "w"})
        threading.Timer(1.0, u.terminate).start()
        t0 = time.time()
        res, err = c.query("DROP DATABASE w")
        check(err is None and 0.5 < time.time() - t0 < 4.5, "DROP waited for a session's end: %s" % (err and err.fields))
        c.terminate()
    finally:
        s.stop()
    check(s.err == "", "msqld's stderr: %r" % s.err)


def review_a8(data, store):
    """Series 7 A-R8: CREATE DATABASE ... TEMPLATE while sessions that joined
    the template after its check write it: each copy is one committed state
    (a transfer's two updates both or neither, an identity's rows equal to
    its last value), and goes on apart from the source."""
    shutil.rmtree(data, ignore_errors=True)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, *threads, *store)
    try:
        p = Client(s.port, params={"database": "postgres"})
        p.query("CREATE DATABASE src")
        c = Client(s.port, params={"database": "src"})
        c.query("CREATE TABLE t(a int PRIMARY KEY, s text, n int)")
        c.query("INSERT INTO t SELECT g, repeat('x', 200), 0 FROM generate_series(1, 100000) g")
        c.query("CREATE TABLE log(i bigint GENERATED ALWAYS AS IDENTITY)")
        c.terminate()
        errors = []
        def writer(k, until):
            try:
                time.sleep(0.01 * k)
                w = Client(s.port, params={"database": "src"})
                rnd = random.Random(k)
                while time.time() < until:
                    x, y = rnd.randint(1, 100000), rnd.randint(1, 100000)
                    for q in ("BEGIN", "UPDATE t SET n = n + 1 WHERE a = %d" % x, "UPDATE t SET n = n - 1 WHERE a = %d" % y,
                              "INSERT INTO log DEFAULT VALUES", "COMMIT"):
                        res, err = w.query(q)
                        if err:
                            errors.append(err.fields)
                w.terminate()
            except Exception as e:
                errors.append(repr(e))
        for k in range(3):
            ts = [threading.Thread(target=writer, args=(j + 1, time.time() + 1.0)) for j in range(4)]
            for t in ts:
                t.start()
            res, err = p.query("CREATE DATABASE c%d TEMPLATE src" % k)
            check(err is None, "a copy while writers join: %s" % (err and err.fields))
            for t in ts:
                t.join()
        check(errors == [], "writers: %s" % errors[:3])
        for k in range(3):
            c = Client(s.port, params={"database": "c%d" % k})
            res, err = c.query("SELECT count(*), sum(n), (SELECT count(*) FROM log), coalesce((SELECT max(i) FROM log), 0) FROM t")
            r = rows_of(res)[0]
            check(r[0] == "100000" and r[1] == "0" and r[2] == r[3], "copy c%d is one committed state: %s" % (k, r))
            res, err = c.query("INSERT INTO log DEFAULT VALUES RETURNING i")
            check(rows_of(res) == [[str(int(r[3]) + 1)]], "the copy's identity goes on: %s" % rows_of(res))
            c.terminate()
        p.terminate()
    finally:
        s.stop()
    check(s.err == "", "msqld's stderr: %r" % s.err)


def review_a10(data, store, seed):
    """Series 7 A-R10: a random life of a server's databases against a model:
    CREATE, DROP, RENAME, TEMPLATE, transactions committed and rolled back,
    restarts (SIGTERM; kill -9 of an OLTP server); at the end the databases,
    their rows and the directory's files are the model's. Then a CREATE's
    file left by a crash (NAME.mdb.new) is removed at the start (was kept)."""
    shutil.rmtree(data, ignore_errors=True)
    rnd = random.Random(seed)
    model = {"postgres": {}}
    names = ["a", "b", "d.e", "F G"]
    qn = lambda n: '"%s"' % n
    def start():
        threads = rnd.choice([1, 2, 4])
        if "--threads" in os.environ.get("MSQLD_ARGS", ""):
            return Server("--data", data, *store)
        return Server("--data", data, "--threads", str(threads), *store)
    s = start()
    sessions = {}
    def sess(db):
        if db not in sessions:
            c = Client(s.port, params={"database": db})
            c.query("CREATE TABLE IF NOT EXISTS kv(k int PRIMARY KEY, v int)")
            sessions[db] = c
        return sessions[db]
    def close_all():
        for c in sessions.values():
            c.terminate()
        sessions.clear()
    def admin(q):
        close_all()
        c = Client(s.port, params={"database": "postgres"})
        res, err = c.query(q)
        c.terminate()
        return err
    try:
        for step in range(80):
            op = rnd.choice(["create", "drop", "rename", "template", "write", "write", "write", "check", "restart"])
            dbs = sorted(model)
            if op == "create":
                n = rnd.choice(names)
                err = admin("CREATE DATABASE %s" % qn(n))
                check((err is None) == (n not in model), "step %d CREATE %s: %s" % (step, n, err and err.fields))
                model.setdefault(n, {})
            elif op == "drop":
                n = rnd.choice(names)
                err = admin("DROP DATABASE IF EXISTS %s" % qn(n))
                check(err is None, "step %d DROP %s: %s" % (step, n, err and err.fields))
                model.pop(n, None)
            elif op == "rename":
                a, b = rnd.choice(names), rnd.choice(names)
                err = admin("ALTER DATABASE %s RENAME TO %s" % (qn(a), qn(b)))
                ok = a in model and b not in model
                check((err is None) == ok, "step %d RENAME %s %s: %s" % (step, a, b, err and err.fields))
                if ok:
                    model[b] = model.pop(a)
            elif op == "template":
                a, b = rnd.choice(dbs), rnd.choice(names)
                err = admin("CREATE DATABASE %s TEMPLATE %s" % (qn(b), qn(a)))
                check((err is None) == (b not in model), "step %d TEMPLATE %s %s: %s" % (step, a, b, err and err.fields))
                if err is None:
                    model[b] = dict(model[a])
            elif op == "write":
                db = rnd.choice(dbs)
                c = sess(db)
                local = dict(model[db])
                c.query("BEGIN")
                for i in range(rnd.randint(1, 4)):
                    k = rnd.randint(1, 15)
                    if rnd.random() < 0.3:
                        c.query("DELETE FROM kv WHERE k = %d" % k)
                        local.pop(k, None)
                    else:
                        v = rnd.randint(1, 1000)
                        c.query("INSERT INTO kv VALUES (%d, %d) ON CONFLICT (k) DO UPDATE SET v = excluded.v" % (k, v))
                        local[k] = v
                if rnd.random() < 0.25:
                    c.query("ROLLBACK")
                else:
                    res, err = c.query("COMMIT")
                    check(err is None, "step %d COMMIT: %s" % (step, err and err.fields))
                    model[db] = local
            elif op == "check":
                db = rnd.choice(dbs)
                res, err = sess(db).query("SELECT k, v FROM kv ORDER BY k")
                got = {int(k): int(v) for k, v in rows_of(res)}
                check(got == model[db], "step %d %s's rows: %s, the model's %s" % (step, db, got, model[db]))
            else:
                close_all()
                if store or rnd.random() < 0.5:
                    s.stop()
                else:
                    s.p.kill()
                    s.p.wait()
                s = start()
        close_all()
        c = Client(s.port, params={"database": "postgres"})
        res, err = c.query("SELECT datname FROM pg_database ORDER BY 1")
        c.terminate()
        check(sorted(r[0] for r in rows_of(res)) == sorted(model), "the databases: %s, the model's %s" % (rows_of(res), sorted(model)))
        for db in model:
            res, err = sess(db).query("SELECT k, v FROM kv ORDER BY k")
            check({int(k): int(v) for k, v in rows_of(res)} == model[db], "%s's rows at the end" % db)
        close_all()
        check(len([f for f in os.listdir(data) if f != "global"]) == len(model), "the files: %s, the model's %s" % (sorted(os.listdir(data)), sorted(model)))
    finally:
        if s.p.poll() is None:
            s.stop()
    with open(os.path.join(data, "left.mdb.new"), "wb") as f:
        f.write(b"x" * 4096)
    s = Server("--data", data)
    try:
        check(not os.path.exists(os.path.join(data, "left.mdb.new")), "a CREATE's file left by a crash is removed")
        c = Client(s.port, params={"database": "postgres"})
        res, err = c.query("SELECT count(*) FROM pg_database WHERE datname = 'left'")
        check(rows_of(res) == [["0"]], "a CREATE's file left by a crash is not served")
        c.terminate()
    finally:
        s.stop()
    check("left by a crash, removed" in s.err, "the removal noted: %r" % s.err)


def review_a12(data):
    """Series 7 A-R12: sequences of one name in two databases, nextval by
    sessions of four threads in both at once: each database's values once
    each, without gaps (a sequence is transactional here), independent of the
    other's; CACHE and CYCLE; the values after a restart."""
    shutil.rmtree(data, ignore_errors=True)
    threads = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, *threads)
    try:
        p = Client(s.port, params={"database": "postgres"})
        for d in ("a", "b"):
            p.query("CREATE DATABASE " + d)
            c = Client(s.port, params={"database": d})
            c.query("CREATE SEQUENCE s")
            c.query("CREATE SEQUENCE cy MAXVALUE 3 CYCLE CACHE 2")
            c.query("CREATE TABLE got(v bigint)")
            c.terminate()
        p.terminate()
        errors = []
        def worker(d, k):
            try:
                c = Client(s.port, params={"database": d})
                for i in range(50):
                    res, err = c.query("INSERT INTO got VALUES (nextval('s'))" if i % 2 else "SELECT nextval('s')")
                    if err:
                        errors.append(err.fields)
                c.terminate()
            except Exception as e:
                errors.append(repr(e))
        ts = [threading.Thread(target=worker, args=(d, k)) for d in ("a", "b") for k in range(6)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        check(errors == [], "nextval in two databases: %s" % errors[:3])
        for d in ("a", "b"):
            c = Client(s.port, params={"database": d})
            res, err = c.query("SELECT count(*), count(DISTINCT v) FROM got")
            check(rows_of(res) == [["150", "150"]], "%s's inserted values: %s" % (d, rows_of(res)))
            res, err = c.query("SELECT last_value FROM s")
            check(rows_of(res) == [["300"]], "%s's sequence: every value once, no gap: %s" % (d, rows_of(res)))
            res, err = c.query("SELECT nextval('cy'), nextval('cy'), nextval('cy'), nextval('cy')")
            check(rows_of(res) == [["1", "2", "3", "1"]], "%s's CYCLE: %s" % (d, rows_of(res)))
            c.terminate()
    finally:
        s.stop()
    s = Server("--data", data)
    try:
        for d, want in (("a", "301"), ("b", "301")):
            c = Client(s.port, params={"database": d})
            res, err = c.query("SELECT nextval('s'), nextval('cy')")
            check(rows_of(res) == [[want, "2"]], "%s's sequences after a restart: %s" % (d, rows_of(res)))
            c.terminate()
    finally:
        s.stop()
    check(s.err == "", "msqld's stderr: %r" % s.err)


def review_a13(data, store):
    """Series 7 A-R13: many databases' statements on four threads while their
    statements are cancelled and their sessions terminated at random (during
    a statement's yields), the domains change (msql_set_domains) and a
    database is copied and dropped with FORCE: only the errors these give,
    the server serves on, stderr empty."""
    shutil.rmtree(data, ignore_errors=True)
    extra = [] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "4"]
    s = Server("--data", data, *extra, "--rebalance", "1", "--statement-slice", "200", *store)
    errors = []
    allowed = {"57014", "57P01", "3D000", "55006", "42P04", "42P01"}
    def note(err):
        if err.fields.get("C") not in allowed:
            errors.append(err.fields)
    try:
        p = Client(s.port, params={"database": "postgres"})
        dbs = ["x0", "x1"]
        for d in dbs:
            p.query("CREATE DATABASE " + d)
            c = Client(s.port, params={"database": d})
            c.query("CREATE TABLE t(a int PRIMARY KEY, b text)")
            c.query("INSERT INTO t SELECT g, repeat('y', 50) FROM generate_series(1, 30000) g")
            c.terminate()
        until = time.time() + 5
        def heavy(k):
            rnd = random.Random(k)
            while time.time() < until:
                try:
                    c = Client(s.port, params={"database": rnd.choice(dbs)})
                    for i in range(10):
                        res, err = c.query(rnd.choice(["SELECT count(*), sum(length(b)) FROM t", "SELECT pg_sleep(0.05)",
                                                       "UPDATE t SET b = 'z' WHERE a = %d" % rnd.randint(1, 30000),
                                                       "SELECT count(*) FROM t t1 JOIN t t2 USING (a) WHERE t1.a < 10000"]))
                        if err:
                            note(err)
                    c.terminate()
                except PgError as e:
                    note(e)
                except (EOFError, ConnectionError, OSError):
                    pass
        def killer():
            c = Client(s.port, params={"database": "postgres"})
            rnd = random.Random(99)
            while time.time() < until:
                res, err = c.query("SELECT pid FROM pg_stat_activity WHERE state = 'active' AND datname <> 'postgres'")
                pids = rows_of(res) if res else []
                if pids:
                    res, err = c.query(rnd.choice(["SELECT pg_cancel_backend(%s)", "SELECT pg_terminate_backend(%s)"]) % rnd.choice(pids)[0])
                    if err:
                        note(err)
                time.sleep(0.01)
        def admin():
            c = Client(s.port, params={"database": "postgres"})
            rnd = random.Random(7)
            while time.time() < until:
                for q in ("SELECT msql_set_domains('%s')" % rnd.choice(["numa", "l3", "0-1@0; 2-3@0"]),
                          rnd.choice(["CREATE DATABASE tmpdb TEMPLATE x0", "DROP DATABASE IF EXISTS tmpdb WITH (FORCE)"])):
                    res, err = c.query(q)
                    if err:
                        note(err)
        ts = [threading.Thread(target=heavy, args=(k,)) for k in range(8)] + [threading.Thread(target=killer), threading.Thread(target=admin)]
        for t in ts:
            t.start()
        for t in ts:
            t.join()
        check(errors == [], "errors beside cancels, terminations and DDL: %s" % errors[:3])
        check(s.p.poll() is None, "msqld serves on")
        res, err = p.query("SELECT count(*) FROM pg_database")
        check(err is None, "msqld answers after it: %s" % (err and err.fields))
        p.terminate()
    finally:
        s.stop()
    check(s.err == "", "msqld's stderr: %r" % s.err)


def review_a14(data):
    """Series 7 A-R14: a database's state is its snapshot's. A memory store's
    file copied in keeps its source's OID; the start gives it another and
    writes it at once (was at the first checkpoint: after a kill -9 every
    start gave it again)."""
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data, "--store", "memory")
    try:
        c = Client(s.port, params={"database": "postgres"})
        c.query("CREATE DATABASE a")
        c.terminate()
    finally:
        s.stop()
    shutil.copy(os.path.join(data, "a.mdb"), os.path.join(data, "c.mdb"))
    s = Server("--data", data, "--store", "memory")
    s.p.kill()
    s.p.wait()
    s = Server("--data", data, "--store", "memory")
    try:
        c = Client(s.port, params={"database": "postgres"})
        res, err = c.query("SELECT datname, oid FROM pg_database ORDER BY 1")
        check(rows_of(res) == [["a", "16384"], ["c", "16385"], ["postgres", "5"]], "the OIDs: %s" % rows_of(res))
        c.terminate()
    finally:
        s.stop()
    check("had the OID" not in s.err, "a new OID given again after a kill -9: %r" % s.err)


def cache_budget(data):
    """docs/msqld-cache-budget-design.md (B1): --cache-budget divided among the
    OLTP stores. Laws: C5 the shares' sum within the budget (or the floors'),
    each share at least the floor; C1 a store's bounds in proportion to its
    share; C4 a store that reads from the device gains, the idle ones keep
    their floors; a memory store has no part; one store gets the budget."""
    MiB = 1 << 20
    Q = "SELECT datname, share, writer_bound, domain_bound, reader_bound, device_reads, resident FROM msql_caches ORDER BY 1"

    def caches(c):
        res, err = c.query(Q)
        check(err is None, "msql_caches: %s" % err)
        return {r[0]: [int(x) for x in r[1:]] for r in rows_of(res)}

    def laws(rows, budget, what, c=None):
        shares = [r[0] for r in rows.values()]
        if c is not None:
            # C5 on the bounds (B-R1): a store's bounds, its threads' and
            # domains' counted, within its share.
            res, err = c.query("SELECT count(*), count(DISTINCT domain) FROM msql_workers")
            t, d = [int(x) for x in rows_of(res)[0]]
            for n, r in rows.items():
                total = r[1] + r[2] * max(d, 1) + r[3] * max(t, 1)
                check(total <= r[0] + 4096, "%s: %s's bounds %d above its share %d (%d threads, %d domains)" % (what, n, total, r[0], t, d))
        check(sum(shares) <= max(budget, 4 * MiB * len(shares)) + len(shares), "%s: the shares' sum %d above the budget %d" % (what, sum(shares), budget))
        check(all(x >= 4 * MiB - 1 for x in shares), "%s: a share below the floor: %s" % (what, shares))
        for n, r in rows.items():
            # writer : domain = 256 : 512 (the defaults), each at least its least.
            if r[1] > 2 * MiB and r[2] > 1 * MiB:
                check(abs(r[2] - 2 * r[1]) <= 2 * MiB, "%s: %s's bounds not in proportion: %s" % (what, n, r))

    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data, "--cache-budget", "64")
    try:
        c = Client(s.port, params={"database": "postgres"})
        rows = caches(c)
        check(list(rows) == ["postgres"], "one store: %s" % rows)
        check(rows["postgres"][0] == 64 * MiB, "one store has the budget: %s" % rows)
        for n in ("a", "b", "c"):
            c.query("CREATE DATABASE " + n)
        rows = caches(c)
        check(sorted(rows) == ["a", "b", "c", "postgres"], "every store has a part: %s" % rows)
        laws(rows, 64 * MiB, "after CREATE", c)
        # Reads from the device in a: its part grows.
        a = Client(s.port, params={"database": "a"})
        a.query("CREATE TABLE t(k int PRIMARY KEY, s text)")
        a.query("INSERT INTO t SELECT g, repeat('x', 600) FROM generate_series(1, 60000) g")
        deadline = time.time() + 20
        grown = False
        while time.time() < deadline and not grown:
            for _ in range(5):
                a.query("SELECT sum(length(s)) FROM t")
            time.sleep(0.3)
            rows = caches(c)
            laws(rows, 64 * MiB, "under reads", c)
            grown = rows["a"][0] > max(rows[n][0] for n in ("b", "c", "postgres"))
        check(grown, "the store read from the device has the larger part: %s" % rows)
        check(rows["a"][4] > 0, "a's device reads counted: %s" % rows)
        # B-R3: what its caches hold, counted; within its share but for the
        # blocks pinned and the contexts' reports between their calls.
        check(0 < rows["a"][5] <= rows["a"][0] * 5 // 4 + 4 * MiB, "a's caches' bytes: %s" % rows)
        a.terminate()
        c.query("DROP DATABASE b")
        rows = caches(c)
        check("b" not in rows, "a dropped store has no part: %s" % rows)
        laws(rows, 64 * MiB, "after DROP")
        c.terminate()
    finally:
        s.stop()
    # Below the floors: each the floor; 8 threads' least bounds within it (B-R1).
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data, "--cache-budget", "1", *([] if "--threads" in os.environ.get("MSQLD_ARGS", "") else ["--threads", "8"]))
    try:
        c = Client(s.port, params={"database": "postgres"})
        c.query("CREATE DATABASE a")
        rows = caches(c)
        laws(rows, 1 * MiB, "a budget below the floors", c)
        c.terminate()
    finally:
        s.stop()
    # One database, no budget given: today's bounds (C6).
    shutil.rmtree(data, ignore_errors=True)
    os.makedirs(data)
    s = Server("--db", os.path.join(data, "one.mdb"))
    try:
        c = Client(s.port, params={"database": "postgres"})
        rows = caches(c)
        r = list(rows.values())
        check(len(r) == 1, "one store: %s" % rows)
        check(list(rows) == ["one"], "--db's database by its name (B-R5): %s" % rows)
        if r and "MEMORIA_SWMR_CACHE_BOUND" not in os.environ and "MEMORIA_SQL_DOMAIN_CACHE" not in os.environ:
            check(r[0][1:4] == [256 * MiB, 512 * MiB, 32 * MiB], "one store's bounds are the defaults: %s" % r)
        c.terminate()
    finally:
        s.stop()
    # B-R1: a budget out of range refused, in the user's terms.
    for bad in ("-5", "1073741825"):
        p = subprocess.run([MSQLD, "--data", data, "--cache-budget", bad, "--superuser-for-unknown", "--listen", "127.0.0.1:0"], capture_output=True, text=True, timeout=30)
        check(p.returncode == 2 and "--cache-budget is MiB from 0" in p.stderr, "--cache-budget %s refused: %s %r" % (bad, p.returncode, p.stderr))
    # A memory store: no part.
    shutil.rmtree(data, ignore_errors=True)
    s = Server("--data", data, "--store", "memory", "--cache-budget", "64")
    try:
        c = Client(s.port, params={"database": "postgres"})
        check(caches(c) == {}, "a memory store has no caches")
        c.terminate()
    finally:
        s.stop()


def streaming(server):
    """docs/sql-streaming-results.md: a query's rows go to the client as the
    plan makes them. A client that does not read holds its query on the
    socket, not its result in the server; the other sessions run meanwhile;
    an error after rows comes after them (S4); a row limit still suspends."""
    def rss():
        for l in open("/proc/%d/status" % server.p.pid):
            if l.startswith("VmRSS"):
                return int(l.split()[1]) // 1024
    c = Client(server.port)
    c.query("DROP TABLE IF EXISTS stream_t")
    c.query("CREATE TABLE stream_t(k int PRIMARY KEY, s text)")
    c.query("INSERT INTO stream_t SELECT x, md5(x::text) || md5((x+1)::text) FROM generate_series(1, 400000) x")
    slow = Client(server.port)
    before = rss()
    # 400,000 rows, about 32 MB of DataRows, not read; of no table (a read
    # context on another thread would fill its caches: not the result).
    slow.send(b"Q", b"SELECT x AS k, md5(x::text) || md5((x+1)::text) AS s FROM generate_series(1, 400000) x\0")
    time.sleep(2)
    grown = rss() - before
    check(grown < 16, "a client not reading: the server grew by %d MiB (its result kept)" % grown)
    res, err = c.query("SELECT count(*) FROM stream_t WHERE k < 100")
    check(err is None and rows_of(res) == [["99"]], "another session meanwhile: %s %s" % (res, err))
    # X-R2: COPY TO STDOUT streams too (it ran its query whole first).
    copier = Client(server.port)
    before = rss()
    copier.send(b"Q", b"COPY (SELECT x, md5(x::text) || md5((x+1)::text) FROM generate_series(1, 400000) x) TO STDOUT\0")
    time.sleep(2)
    grown = rss() - before
    check(grown < 16, "COPY TO a client not reading: the server grew by %d MiB" % grown)
    copier.sock.close()
    # X-R2: pg_terminate_backend ends a session blocked writing to a client
    # that does not read (its cancel waited for a next row that never came).
    blocked = Client(server.port)
    res, err = blocked.query("SELECT pg_backend_pid()")
    bpid = rows_of(res)[0][0]
    blocked.send(b"Q", b"SELECT x, md5(x::text) || md5((x+1)::text) FROM generate_series(1, 400000) x\0")
    time.sleep(1)
    res, err = c.query("SELECT pg_terminate_backend(%s)" % bpid)
    check(err is None and rows_of(res) == [["t"]], "terminate: %s %s" % (res, err))
    gone = False
    for _ in range(50):
        res, err = c.query("SELECT count(*) FROM pg_stat_activity WHERE pid = %s" % bpid)
        if rows_of(res) == [["0"]]:
            gone = True
            break
        time.sleep(0.1)
    check(gone, "a session blocked writing outlived pg_terminate_backend")
    blocked.sock.close()
    # The slow client reads it all, in order, the tag counting it.
    res, err = slow.results()
    check(err is None and len(rows_of(res)) == 400000 and res[-1][2] == "SELECT 400000", "the slow client's rows: %s" % (res[-1][2] if res else err))
    check(rows_of(res)[:2] == [["1", "c4ca4238a0b923820dcc509a6f75849bc81e728d9d4c2f636f067f89cc14862c"],
                               ["2", "c81e728d9d4c2f636f067f89cc14862ceccbc87e4b5ce2fe28308fd9f2a7baf3"]], "the first rows")
    slow.terminate()
    # S4: rows, then the error.
    c.send(b"Q", b"SELECT 10 / (5 - x) FROM generate_series(1, 9) x\0")
    kinds = []
    while True:
        t, b = c.recv()
        kinds.append(t)
        if t == b"Z":
            break
    check(kinds == [b"T", b"D", b"D", b"D", b"D", b"E", b"Z"], "an error after rows: %s" % kinds)
    # A row limit (extended Execute): suspended as before, then run to its end streamed.
    c.send(b"P", b"\0SELECT k FROM stream_t WHERE k <= 10 ORDER BY k\0\0\0")
    c.send(b"B", b"\0\0" + struct.pack("!hhh", 0, 0, 0))
    c.send(b"E", b"\0" + struct.pack("!i", 3))
    c.send(b"E", b"\0" + struct.pack("!i", 0))
    c.send(b"S")
    res, err = c.results()
    tags = [r[2] for r in res if r[2] not in ("PARSE", "BIND")]
    check(err is None and tags == ["SUSPENDED", "SELECT 7"], "a row limit, then the rest: %s %s" % (tags, err))
    check([r for x in res for r in x[1]] == [[str(i).encode()] for i in range(1, 11)], "the portal's rows: %s" % res)
    c.query("DROP TABLE stream_t")
    c.terminate()


def top_n(server):
    """docs/sql-top-n.md, T2: a sort under a LIMIT holds LIMIT + OFFSET rows,
    not its input: the server's peak memory for 5 of 3M rows stays small
    (the whole sort held about 80 MiB)."""
    def status(key):
        for l in open("/proc/%d/status" % server.p.pid):
            if l.startswith(key):
                return int(l.split()[1]) // 1024
    c = Client(server.port)
    c.query("SELECT 1")
    with open("/proc/%d/clear_refs" % server.p.pid, "w") as f:
        f.write("5")   # VmHWM from the current RSS
    before = status("VmRSS")
    # Integer keys: no strings made (a statement's computed strings are kept
    # to its end, docs/sql-top-n.md "What it does not bound").
    res, err = c.query("SELECT x, x % 1000003 FROM generate_series(1, 3000000) x ORDER BY x % 1000003 DESC, x LIMIT 3 OFFSET 2")
    check(err is None and rows_of(res) == [["1000001", "1000001"], ["2000004", "1000001"], ["1000000", "1000000"]], "top-N's rows: %s %s" % (res, err))
    grown = status("VmHWM") - before
    check(grown < 24, "5 of 3M rows: the server's peak grew by %d MiB" % grown)
    # docs/sql-work-mem.md, W1: a SELECT's computed strings released per row
    # (they were kept to its end: +250 MiB).
    with open("/proc/%d/clear_refs" % server.p.pid, "w") as f:
        f.write("5")
    before = status("VmRSS")
    res, err = c.query("SELECT count(*), max(md5(x::text)) FROM (SELECT x, md5(x::text) AS m FROM generate_series(1, 2000000) x) s WHERE m > 'f'")
    grown = status("VmHWM") - before
    check(err is None and rows_of(res)[0][0] in ("125557", b"125557"), "W1's rows: %s %s" % (res, err))
    check(grown < 24, "md5 of 2M rows: the server's peak grew by %d MiB" % grown)
    # W3: a sort past work_mem (4MB) spills; the whole sort held about 260 MiB.
    with open("/proc/%d/clear_refs" % server.p.pid, "w") as f:
        f.write("5")
    before = status("VmRSS")
    res, err = c.query("SELECT x, md5(x::text) FROM generate_series(1, 3000000) x ORDER BY md5(x::text) LIMIT 2 OFFSET 2999990")
    grown = status("VmHWM") - before
    check(err is None and [r[0] for r in rows_of(res)] in (["1755283", "1367848"], [b"1755283", b"1367848"]), "W3's rows: %s %s" % (res, err))
    # Bound 32: a thread's first spill begins its results store's writer
    # there, about 24 MiB kept and reused by its later spills (SS6b,
    # docs/writer-block-state.md: 36 MiB before the writer's state went by
    # position); on a warm thread it grows 2 to 5 MiB.
    check(grown < 32, "a sort of 3M rows: the server's peak grew by %d MiB" % grown)
    # W4: GROUP BY past work_mem spills to partitions; in memory it held about 900 MiB.
    with open("/proc/%d/clear_refs" % server.p.pid, "w") as f:
        f.write("5")
    before = status("VmRSS")
    res, err = c.query("SELECT count(*), sum(c) FROM (SELECT x % 1000000 AS k, count(*) AS c, max(md5(x::text)) FROM generate_series(1, 2000000) x GROUP BY 1) s")
    grown = status("VmHWM") - before
    check(err is None and [str(v, "ascii") if isinstance(v, bytes) else v for v in rows_of(res)[0]] == ["1000000", "2000000"], "W4's rows: %s %s" % (res, err))
    check(grown < 40, "1M groups: the server's peak grew by %d MiB" % grown)
    # W5: a hash join whose inner side is past work_mem runs in batches; in memory about 235 MiB.
    with open("/proc/%d/clear_refs" % server.p.pid, "w") as f:
        f.write("5")
    before = status("VmRSS")
    res, err = c.query("SELECT count(*), max(b.m) FROM generate_series(1, 2000000) a(x) JOIN (SELECT x, md5(x::text) AS m FROM generate_series(1, 2000000) x) b ON a.x = b.x")
    grown = status("VmHWM") - before
    check(err is None and [str(v, "ascii") if isinstance(v, bytes) else v for v in rows_of(res)[0]] == ["2000000", "fffffe98d0963d27015c198262d97221"], "W5's rows: %s %s" % (res, err))
    check(grown < 40, "a join of 2M rows: the server's peak grew by %d MiB" % grown)
    c.terminate()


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
        streaming(s)
        top_n(s)
        review_q21(s.port)
        review_q26(s.port)
        review_q27(s.port)
        review_q31(s.port)
        review_q32(s.port)
        review_q35(s.port)
        review_q38(s.port)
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
        check(data[:1] == b"v" and struct.unpack("!ii", data[5:13]) == (0x30000, 1) and b"_pq_.foo" in data, "NegotiateProtocolVersion: %r" % data[:40])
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
    oltp_durable(os.path.join(WORK, "oltp.db"))
    oltp_no_sync(os.path.join(WORK, "ons.db"))
    readers_beside_writers(os.path.join(WORK, "rw.db"))
    writing_ctes_beside(os.path.join(WORK, "wc.db"))
    domains(os.path.join(WORK, "dom.db"))
    workers(os.path.join(WORK, "wk.db"))
    rebalancing(os.path.join(WORK, "rb.db"))
    serial_equivalence(os.path.join(WORK, "se.db"))
    client_gone(os.path.join(WORK, "cg.db"))
    backend_signals(os.path.join(WORK, "bs.db"))
    ddl_beside_reads(os.path.join(WORK, "dr.db"))
    sequences_across_threads(os.path.join(WORK, "sq.db"))
    sequences_wait_writer(os.path.join(WORK, "sw.db"))
    many_databases(os.path.join(WORK, "data"))
    review_a1(os.path.join(WORK, "data-a1"))
    review_a2(os.path.join(WORK, "data-a2"))
    review_a3(os.path.join(WORK, "data-a3"))
    review_a4(os.path.join(WORK, "data-a4"))
    review_a5(os.path.join(WORK, "data-a5"))
    review_a8(os.path.join(WORK, "data-a8"), [])
    review_a8(os.path.join(WORK, "data-a8m"), ["--store", "memory"])
    review_a10(os.path.join(WORK, "data-a10"), [], 11)
    review_a10(os.path.join(WORK, "data-a10m"), ["--store", "memory"], 12)
    review_a12(os.path.join(WORK, "data-a12"))
    review_a13(os.path.join(WORK, "data-a13"), [])
    review_a13(os.path.join(WORK, "data-a13m"), ["--store", "memory"])
    review_a14(os.path.join(WORK, "data-a14"))
    cache_budget(os.path.join(WORK, "data-cb"))

    # SCRAM and TLS: a password file and a self-signed certificate.
    verifier = subprocess.run([MSQLD, "--make-verifier"], input="pencil\n", capture_output=True, text=True).stdout.strip()
    passwords = os.path.join(WORK, "passwords")
    with open(passwords, "w") as f:
        f.write("# test\nalice:%s\n" % verifier)
    cert, key = os.path.join(WORK, "cert.pem"), os.path.join(WORK, "key.pem")
    subprocess.run(["openssl", "req", "-x509", "-newkey", "ec", "-pkeyopt", "ec_paramgen_curve:prime256v1", "-nodes", "-subj", "/CN=localhost",
                    "-days", "2", "-keyout", key, "-out", cert], check=True, capture_output=True)
    scram_and_tls(passwords, cert, key)
    role_login(passwords)

    if failures:
        sys.stderr.write("%d failed\n" % len(failures))
        sys.exit(1)
    print("ok")


main()
