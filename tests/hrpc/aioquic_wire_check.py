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

"""HRPC over QUIC against an independent QUIC stack (docs/hrpc-quic.md, "Tests",
step 9): aioquic as the client, Memoria's reactor_hrpc_tests_server as the
server, on 127.0.0.1. Not part of the build; run by hand:

    python3 -m venv venv && venv/bin/pip install aioquic
    venv/bin/python -I tests/hrpc/aioquic_wire_check.py \\
        --server build/dev/tests/hrpc/reactor_hrpc_tests_server \\
        --client build/dev/tests/hrpc/reactor_hrpc_tests_client \\
        --runner tests/hrpc/run_client_server.sh

The script frames every message itself (the 16-byte stream preambles, the
16-byte message headers, the endpoint ID field) from the text of the design
document. Only the Writ documents inside the messages come from Memoria: the
client program prints them (its hidden test "[wire-dump]"). Each check runs
against a fresh server, which serves one session:

  call            the control stream with its preamble and SESSION_START, the
                  server's control stream and SESSION_START read back, a CALL
                  on stream 0, the RETURN and FIN read back and compared byte
                  for byte, then CONNECTION_CLOSE HRPC_NO_ERROR.
  bad-preamble    a unidirectional stream of type 7: the server closes the
                  connection with HRPC_STREAM_CREATION_ERROR (0x06).
  second-control  a second control stream: HRPC_PROTOCOL_ERROR (0x02).
  wrong-call-id   a CALL on stream 0 whose header names call 4:
                  HRPC_PROTOCOL_ERROR.
"""

import argparse
import asyncio
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import time

from aioquic.asyncio import connect
from aioquic.asyncio.protocol import QuicConnectionProtocol
from aioquic.quic.configuration import QuicConfiguration
from aioquic.quic.events import ConnectionTerminated, StreamDataReceived, StreamReset

ALPN = "hrpc/1"
PROTOCOL_VERSION = 2

# MessageType
SESSION_START = 0
CALL = 2
RETURN = 3

# HeaderOptF
ENDPOINT_ID = 2

# NORMAL_RQ_TEST (tests/hrpc/hrpc_tests_common.hpp): atoms 0 to 3.
NORMAL_RQ_TEST = (12704329573075247253, 13343965424605052971, 597559489269328553, 124611251894768530)

HRPC_NO_ERROR = 0x00
HRPC_PROTOCOL_ERROR = 0x02
HRPC_STREAM_CREATION_ERROR = 0x06


def preamble(kind, channel=0, call_id=0):
    # u8 type, u8 reserved, u16 channel code, u32 reserved, u64 call ID; LE.
    return struct.pack("<BBHIQ", kind, 0, channel, 0, call_id)


def header(size, kind, call_id, channel=0, optionals=0):
    # u32 size; u32 bits: type 0-5, channel 8-23, optional fields 24-27; u64 call ID.
    bits = kind | (channel << 8) | (optionals << 24)
    return struct.pack("<IIQ", size, bits, call_id)


def message(kind, call_id, doc, endpoint=None):
    extra = b""
    optionals = 0
    if endpoint is not None:
        optionals = ENDPOINT_ID
        extra = struct.pack("<4Q", *endpoint)
    size = 16 + len(extra) + len(doc)
    return header(size, kind, call_id, optionals=optionals) + extra + doc


def parse_header(data):
    size, bits, call_id = struct.unpack_from("<IIQ", data, 0)
    return size, bits & 0x3F, (bits >> 8) & 0xFFFF, (bits >> 24) & 0xF, call_id


class Peer(QuicConnectionProtocol):
    def __init__(self, *args, **kwargs):
        super().__init__(*args, **kwargs)
        self.streams = {}
        self.ended = set()
        self.resets = {}
        self.terminated = None
        self.changed = asyncio.Event()

    def quic_event_received(self, event):
        if isinstance(event, StreamDataReceived):
            self.streams.setdefault(event.stream_id, bytearray()).extend(event.data)
            if event.end_stream:
                self.ended.add(event.stream_id)
        elif isinstance(event, StreamReset):
            self.resets[event.stream_id] = event.error_code
        elif isinstance(event, ConnectionTerminated):
            self.terminated = event
        self.changed.set()

    async def until(self, predicate, timeout=5.0):
        deadline = time.monotonic() + timeout
        while not predicate():
            left = deadline - time.monotonic()
            if left <= 0:
                return False
            self.changed.clear()
            try:
                await asyncio.wait_for(self.changed.wait(), left)
            except asyncio.TimeoutError:
                return False
        return True


class Check:
    def __init__(self, name):
        self.name = name
        self.failures = 0

    def expect(self, condition, what):
        print(("ok   " if condition else "FAIL ") + self.name + ": " + what)
        if not condition:
            self.failures += 1
        return condition


async def run_check(name, port, ca_file, docs):
    config = QuicConfiguration(is_client=True, alpn_protocols=[ALPN], server_name="localhost")
    config.load_verify_locations(ca_file)
    check = Check(name)
    async with connect("127.0.0.1", port, configuration=config, create_protocol=Peer) as peer:
        quic = peer._quic
        check.expect(quic.tls.alpn_negotiated == ALPN, "ALPN " + str(quic.tls.alpn_negotiated))
        control = quic.get_next_available_stream_id(is_unidirectional=True)
        check.expect(control == 2, "the client's control stream is stream 2")
        start = message(SESSION_START, PROTOCOL_VERSION, docs["session_start"])
        quic.send_stream_data(control, preamble(0) + start)
        peer.transmit()

        if name == "call":
            # The server's control stream: its preamble, then its SESSION_START.
            ok = await peer.until(lambda: len(peer.streams.get(3, b"")) >= 32)
            check.expect(ok, "the server opens its control stream, stream 3")
            if ok:
                data = bytes(peer.streams[3])
                check.expect(data[:16] == preamble(0), "its preamble: type 0, every other field zero")
                size, kind, channel, optionals, call_id = parse_header(data[16:])
                check.expect(kind == SESSION_START and call_id == PROTOCOL_VERSION and channel == 0,
                             "then SESSION_START, protocol version %d (type %d, version %d, %d bytes)"
                             % (PROTOCOL_VERSION, kind, call_id, size))
            stream = quic.get_next_available_stream_id()
            check.expect(stream == 0, "the first call stream is stream 0")
            # The caller keeps its side open until the response has come.
            quic.send_stream_data(stream, message(CALL, stream, docs["call"], NORMAL_RQ_TEST))
            peer.transmit()
            ok = await peer.until(lambda: stream in peer.ended or stream in peer.resets)
            check.expect(ok and stream in peer.ended, "the RETURN comes on stream 0 with FIN")
            data = bytes(peer.streams.get(stream, b""))
            if len(data) >= 16:
                size, kind, channel, optionals, call_id = parse_header(data)
                check.expect(kind == RETURN and call_id == stream and size == len(data) and optionals == 0,
                             "one RETURN for call 0 (type %d, call %d, %d of %d bytes)" % (kind, call_id, size, len(data)))
                check.expect(data[16:] == docs["return"], "its document is the response 1 + 2 = 3, byte for byte")
            quic.send_stream_data(stream, b"", end_stream=True)
            peer.transmit()
            await asyncio.sleep(0.05)
            quic.close(error_code=HRPC_NO_ERROR, reason_phrase="done")
            peer.transmit()
            await asyncio.sleep(0.05)
        else:
            if name == "bad-preamble":
                other = quic.get_next_available_stream_id(is_unidirectional=True)
                quic.send_stream_data(other, preamble(7))
                expected = HRPC_STREAM_CREATION_ERROR
            elif name == "second-control":
                other = quic.get_next_available_stream_id(is_unidirectional=True)
                quic.send_stream_data(other, preamble(0))
                expected = HRPC_PROTOCOL_ERROR
            else:   # wrong-call-id
                stream = quic.get_next_available_stream_id()
                quic.send_stream_data(stream, message(CALL, 4, docs["call"], NORMAL_RQ_TEST))
                expected = HRPC_PROTOCOL_ERROR
            peer.transmit()
            ok = await peer.until(lambda: peer.terminated is not None)
            t = peer.terminated
            check.expect(ok, "the server closes the connection")
            if t is not None:
                check.expect(t.error_code == expected,
                             "with application error 0x%02x (got 0x%02x, frame type %s, reason %r)"
                             % (expected, t.error_code, t.frame_type, t.reason_phrase))
    return check.failures


def wait_udp(port, timeout=10.0):
    hex_port = ":%04X" % port
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        with open("/proc/net/udp") as f:
            for line in f.readlines()[1:]:
                fields = line.split()
                if fields[1].endswith(hex_port):
                    return True
        time.sleep(0.1)
    return False


def dump_docs(args):
    env = dict(os.environ, MEMORIA_HRPC_CATCH_ARGS="[wire-dump]")
    out = subprocess.run([args.runner, args.server, args.client, "quic", str(args.port), "60"],
                         stdin=subprocess.DEVNULL, capture_output=True, text=True, env=env, timeout=120)
    docs = {}
    for line in out.stdout.splitlines():
        parts = line.split()
        if len(parts) == 3 and parts[0] == "wire-dump":
            docs[parts[1]] = bytes.fromhex(parts[2])
    if set(docs) != {"session_start", "call", "return"}:
        sys.exit("the client printed no documents (exit %d):\n%s%s" % (out.returncode, out.stdout, out.stderr))
    return docs


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--server", required=True)
    parser.add_argument("--client", required=True)
    parser.add_argument("--runner", required=True)
    parser.add_argument("--port", type=int, default=3160)
    parser.add_argument("--checks", default="call,bad-preamble,second-control,wrong-call-id")
    args = parser.parse_args()

    docs = dump_docs(args)
    for k, v in docs.items():
        print("document %s: %d bytes" % (k, len(v)))

    failures = 0
    for name in args.checks.split(","):
        pki = tempfile.mkdtemp(prefix="memoria-aioquic-")
        server = subprocess.Popen(
            ["timeout", "30", args.server, "--transport", "quic", "--port", str(args.port), "--pki", pki],
            stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
        try:
            if not wait_udp(args.port) or not os.path.exists(os.path.join(pki, "ca.pem")):
                print("FAIL %s: the server did not start" % name)
                failures += 1
                continue
            failures += asyncio.run(run_check(name, args.port, os.path.join(pki, "ca.pem"), docs))
            try:
                output, _ = server.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                server.kill()
                output, _ = server.communicate()
            for line in output.splitlines():
                if "Server" in line or "session" in line.lower():
                    print("     server: " + line)
        finally:
            if server.poll() is None:
                server.kill()
                server.wait()
            shutil.rmtree(pki, ignore_errors=True)
    print("%s: %d failures" % ("PASS" if failures == 0 else "FAIL", failures))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
