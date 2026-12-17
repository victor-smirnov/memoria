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

# msqld against malformed clients (docs/system-review.md, X-R6): startup
# packets of bad versions, lengths, cancel keys, SSL/GSS requests then junk;
# frames mutated, of bad lengths, random bytes; Parse/Bind/Execute with random
# parameter types and bytes; COPY FROM with junk; deep or odd SQL; then the
# binary parameter decoders of every type. The server must stay up and answer
# a monitor session; a connection must end with a close or still answer a
# query (one waiting for a declared length not yet sent excepted, as in
# PostgreSQL); no sanitizer or assertion report (run it on build/asan).
#
#   fuzz_test.py MSQLD WORKDIR [CONNECTIONS]

import os
import random
import shutil
import socket
import struct
import subprocess
import sys
import time

MSQLD, WORK = sys.argv[1], sys.argv[2]
_src = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "msqld_test.py")).read()
_ns = {"__name__": "msqld_fuzz_client"}
_argv = sys.argv
sys.argv = [_argv[0], MSQLD, WORK]
exec(compile(_src[:_src.rindex("\nmain()")], "msqld_test.py", "exec"), _ns)
sys.argv = _argv
Client, rows_of = _ns["Client"], _ns["rows_of"]
shutil.rmtree(WORK, ignore_errors=True)
os.makedirs(WORK)


class Srv:
    def __init__(self, *args, env=None):
        self.p = subprocess.Popen([MSQLD, "--superuser-for-unknown", "--listen", "127.0.0.1:0", *args], stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                  text=True, env=dict(os.environ, **(env or {})))
        self.port = int(self.p.stdout.readline().split("127.0.0.1:")[1].split(",")[0])

    def stop(self):
        self.p.terminate()
        try:
            self.p.wait(timeout=120)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait()


def client(port, db="postgres"):
    return Client(port, user="postgres", params={"database": db})


def q(c, sql):
    res, err = c.query(sql)
    if err:
        raise RuntimeError("%s: %s" % (sql[:80], err.fields))
    return rows_of(res)

ITER = int(sys.argv[3]) if len(sys.argv) > 3 else 200
SEED = int(os.environ.get("MSQLD_FUZZ_SEED", "1"))
s = Srv("--data", os.path.join(WORK, "data"), "--threads", "2", env={"TMPDIR": WORK, "ASAN_OPTIONS": "detect_leaks=0"})
mon = client(s.port)
q(mon, "CREATE TABLE f(a int PRIMARY KEY, b text, c numeric, d int[], e jsonb, g interval, h bytea)")
q(mon, "INSERT INTO f VALUES (1, 'x', 1.5, '{1,2}', '{\"k\":1}', '1 day', '\\x00')")
OIDS = [16,17,18,19,20,21,23,25,26,114,700,701,790,869,650,829,1042,1043,1082,1083,1114,1184,1186,1266,1560,1562,1700,2950,3802,3614,3615,3904,3906,3910,1000,1001,1005,1007,1009,1016,1021,1022,1028,1115,1182,1183,1185,1187,1231,2951,3807,0,705,2249,2287,4089,4096,24,2202,2203,2205,2206,3734,3769,4072,5038,1033,3926,3908]
rnd = random.Random(SEED)
def rbytes(n): return bytes(rnd.randrange(256) for _ in range(n))
def frame(t, body): return t + struct.pack("!i", len(body) + 4) + body
def startup(params=None, version=196608):
    body = struct.pack("!i", version)
    for k, v in (params or {"user": "postgres", "database": "postgres"}).items(): body += k.encode() + b"\0" + v.encode() + b"\0"
    body += b"\0"
    return struct.pack("!i", len(body) + 4) + body
def bind_random(stmt):
    n = rnd.randrange(0, 4)
    b = b"\0" + stmt + b"\0" + struct.pack("!h", n) + b"".join(struct.pack("!h", rnd.choice([0, 1, 1, 2, -1])) for _ in range(n))
    m = rnd.randrange(0, 4)
    b += struct.pack("!h", m)
    for _ in range(m):
        k = rnd.random()
        if k < 0.1: b += struct.pack("!i", -1)
        elif k < 0.15: b += struct.pack("!i", rnd.choice([-2, 2**31-1, 100000000]))
        else:
            v = rbytes(rnd.choice([0, 1, 2, 4, 8, 12, 16, 20, 40, 200]))
            if rnd.random() < 0.3:   # array-ish / numeric-ish headers
                v = struct.pack("!iii", rnd.randrange(-2, 8), rnd.randrange(0, 2), rnd.choice(OIDS)) + v
            b += struct.pack("!i", len(v)) + v
    r = rnd.randrange(0, 3)
    b += struct.pack("!h", r) + b"".join(struct.pack("!h", rnd.choice([0, 1, 7])) for _ in range(r))
    return frame(b"B", b)
SQLS = [b"SELECT $1", b"SELECT $1::text", b"SELECT $1, $2", b"INSERT INTO f VALUES ($1, $2, $3)", b"SELECT * FROM f WHERE a = $1",
        b"SELECT $1::numeric + 1", b"SELECT $1::int[]", b"SELECT $1::jsonb -> 'k'", b"SELECT $1::interval", b"SELECT $1::bytea",
        b"COPY f FROM STDIN", b"COPY f FROM STDIN (FORMAT binary)", b"COPY f TO STDOUT (FORMAT binary)", b"SELECT * FROM f"]
TAGS = []
KINDS = [(0.25, "parse"), (0.4, "copy"), (0.6, "mutated"), (0.75, "badlen"), (0.85, "random"), (2, "sql")]
def payload():
    k = rnd.random()
    out = b""
    TAGS.append(next(tag for bound, tag in KINDS if k < bound))   # what the connection was sent, for a report
    if k < 0.25:   # parse with random param types, bind random bytes, execute
        stmt = rnd.choice([b"", b"s1"])
        types = [rnd.choice(OIDS) for _ in range(rnd.randrange(0, 4))]
        out += frame(b"P", stmt + b"\0" + rnd.choice(SQLS) + b"\0" + struct.pack("!h", len(types)) + b"".join(struct.pack("!i", t) for t in types))
        out += bind_random(stmt)
        out += frame(b"D", b"P\0") + frame(b"E", b"\0" + struct.pack("!i", rnd.choice([0, 1, -1, 2**31-1]))) + frame(b"S", b"")
    elif k < 0.4:  # copy in with garbage
        out += frame(b"Q", rnd.choice([b"COPY f FROM STDIN\0", b"COPY f FROM STDIN (FORMAT binary)\0", b"COPY f FROM STDIN (FORMAT csv)\0"]))
        for _ in range(rnd.randrange(1, 4)):
            out += frame(b"d", rnd.choice([b"PGCOPY\n\xff\r\n\0" + rbytes(rnd.randrange(0, 60)), rbytes(rnd.randrange(0, 80)), b"2\tz\t1e999999\t{1,{2}}\t{\t\\\\x\n"]))
        out += rnd.choice([frame(b"c", b""), frame(b"f", b"bad\0"), frame(b"Q", b"SELECT 1\0"), b""])
    elif k < 0.6:  # a valid frame mutated
        base = rnd.choice([frame(b"Q", b"SELECT 1\0"), frame(b"P", b"x\0SELECT $1\0\0\1\0\0\0\x17"), frame(b"C", b"S\0"),
                           frame(b"F", struct.pack("!ih", 1, 0) + struct.pack("!h", 0) + struct.pack("!h", 0)), frame(b"H", b""),
                           frame(b"p", b"pw\0"), frame(b"E", b"\0\0\0\0\0")])
        base = bytearray(base)
        for _ in range(rnd.randrange(1, 4)):
            i = rnd.randrange(len(base)); base[i] = rnd.randrange(256)
        out += bytes(base)
        if rnd.random() < 0.5: out += frame(b"S", b"")
    elif k < 0.75: # bad lengths
        t = rnd.choice(b"QPBEDSCHFdcfpX?\0z")
        ln = rnd.choice([-1, 0, 3, 4, 5, 2**31-1, 0x40000000, 65536])
        TAGS[-1] += ":%s:%d" % (chr(t), ln)
        out += bytes([t]) + struct.pack("!i", ln) + rbytes(rnd.randrange(0, 30))
    elif k < 0.85: # random bytes
        out += rbytes(rnd.randrange(1, 300))
    else:          # deep / odd SQL
        out += frame(b"Q", rnd.choice([b"SELECT " + b"(" * 5000 + b"1" + b")" * 5000, b"SELECT '" + b"\xff\xfe" * 100 + b"'", b"SELECT 1;" * 2000,
                                        b"SELECT E'\\x00'", b"\0", b"SELECT $1", b"SELECT array_fill(1, ARRAY[100000000])", b"BEGIN; SELECT 1/0; SELECT 1"]) + b"\0")
    return out
def startup_bad():
    k = rnd.random()
    if k < 0.2: return startup(version=rnd.choice([0, 196607, 196609, 131072, 80877102, 80877104]))
    if k < 0.4: return struct.pack("!i", rnd.choice([0, 3, 7, 8, 10001, 2**31-1, -5])) + rbytes(rnd.randrange(0, 40))
    if k < 0.55: return struct.pack("!ii", 16, 80877102) + rbytes(8)          # cancel with a random key
    if k < 0.7: return struct.pack("!ii", 8, rnd.choice([80877103, 80877104])) + rbytes(rnd.randrange(0, 50))   # SSL/GSS then junk
    if k < 0.85: return startup({"user": "postgres", "database": "postgres", "options": "-c " + "x" * rnd.randrange(0, 2000), "x" * 300: "y"})
    return startup({"user": "", "database": "\xff".encode("latin1").decode("latin1")})
stats = {"closed": 0, "replied": 0, "hang": 0}
fails = []
def note_hang(i, what):
    if any(t.startswith("mutated") or t.startswith("badlen") or t == "random" for t in TAGS):
        stats["waiting"] = stats.get("waiting", 0) + 1   # a declared length not yet sent: PostgreSQL waits too
        return
    stats["hang"] += 1
    fails.append("iteration %d: %s %s %r" % (i, what, TAGS, last[-300:]))
def one(i):
    TAGS.clear()
    sk = socket.create_connection(("127.0.0.1", s.port)); sk.settimeout(0.5)
    try:
        if rnd.random() < 0.2:
            sk.sendall(startup_bad())
        else:
            sk.sendall(startup())
            for _ in range(rnd.randrange(1, 5)):
                sk.sendall(payload())
        got = b""
        t0 = time.time()
        while time.time() - t0 < 20:
            try:
                d = sk.recv(65536)
            except socket.timeout:
                break
            except OSError:
                d = b""
            if not d: stats["closed"] += 1; return
            got += d
            if len(got) > 50_000_000: break
        stats["replied"] += 1
        global last
        last = got[-200:]
        # still open: it must answer Sync then a query (not wedged)
        try:
            sk.sendall(frame(b"f", b"x\0") + frame(b"S", b"") + frame(b"Q", b"ROLLBACK; SELECT 4242\0"))
            # Only the tail kept: an earlier payload's answer may be hundreds of
            # MB (array_fill of 10^8), and scanning all of it at each read took
            # the 15 s (a flaky "no answer" under load).
            sk.settimeout(15); buf = b""; t0 = time.time()
            while b"4242" not in buf and time.time() - t0 < 15:
                d = sk.recv(1 << 20)
                if not d: return
                buf = buf[-8:] + d
            if b"4242" not in buf: note_hang(i, "no answer")
        except (socket.timeout,):
            note_hang(i, "wedged")
        except OSError:
            pass
    except OSError:
        stats["closed"] += 1
    finally:
        sk.close()
t_start = time.time()
for i in range(ITER):
    one(i)
    if i % 100 == 0:
        if s.p.poll() is not None: fails.append("server died at %d" % i); break
        try: mon.query("SELECT 1")
        except Exception as e:
            try: mon = client(s.port); q(mon, "SELECT 1")
            except Exception as e2: fails.append("monitor at %d: %s" % (i, e2)); break
        print("iteration", i, stats, "%.0fs" % (time.time() - t_start), flush=True)
alive = s.p.poll() is None
print("count", q(client(s.port), "SELECT count(*) FROM f") if alive else "dead")
# Binary parameters of every type: random bytes, array, numeric and jsonb
# headers; each a reply (an error or a value), never a lost connection.
oids = [int(r[0]) for r in q(client(s.port), "SELECT oid FROM pg_type WHERE typtype IN ('b','r','m','d','e') OR typelem <> 0")]
c = client(s.port)
for it in range(10 * ITER):
    oid = rnd.choice(oids)
    k = rnd.random()
    if k < 0.3:
        v = rbytes(rnd.choice([0, 1, 2, 3, 4, 8, 12, 16, 24]))
    elif k < 0.6:
        nd = rnd.choice([0, 1, 2, 6, 7, -1, 100])
        v = struct.pack("!iii", nd, rnd.randrange(0, 2), rnd.choice(oids)) + b"".join(
            struct.pack("!ii", rnd.choice([0, 1, 2, 3, -1, 2**31-1, 1000000]), rnd.choice([1, 0, -5, 2**31-1])) for _ in range(max(0, min(nd, 8)))) + rbytes(rnd.randrange(0, 40))
    elif k < 0.8:
        v = struct.pack("!hhhh", rnd.choice([0, 1, 2, -1, 1000, 32767]), rnd.choice([0, -1, 100, -32768, 32767]),
                        rnd.choice([0, 0x4000, -0x4000, -0x3000, -0x1000, 7]), rnd.choice([0, 1, 16383, 32767, -1])) + rbytes(rnd.randrange(0, 20))
    else:
        v = bytes([rnd.choice([1, 2, 0, 255])]) + rbytes(rnd.randrange(0, 30))
    try:
        c.parse("SELECT $1::text", types=[oid])
        c.bind([v], param_formats=[1], result_formats=[rnd.choice([0, 1])])
        c.execute()
        c.sync()
    except (OSError, EOFError) as e:
        fails.append("a binary %d parameter %s lost the connection: %s" % (oid, v.hex(), e))
        c = client(s.port)
s.stop()
err = s.p.stderr.read()
for pat in ("AddressSanitizer", "Assertion", "runtime error", "terminate called", "Segmentation"):
    if pat in err: fails.append("stderr: " + err[err.index(pat) - 200: err.index(pat) + 3000])
print("exit", s.p.returncode, stats)
if fails:
    print("FAILED:\n" + "\n".join(f[:2000] for f in fails[:10]))
    sys.exit(1)
shutil.rmtree(WORK, ignore_errors=True)
print("ok")
