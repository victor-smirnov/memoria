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

# Review Q-R20 (docs/sql-ctr-review.md): datascope over damaged stores. Each
# relation over a store with one damaged node (a system container's, a user
# container's root) gives rows or an error, never a crash, a hang or memory
# without bound (docs/datascope-design.md: "a query over a damaged store
# returns what is readable").
#
# usage: damaged_store_test.py DATASCOPE MAKE_STORE   (files in TMPDIR)

import os
import resource
import shutil
import subprocess
import sys
import tempfile

DATASCOPE, MAKE_STORE = sys.argv[1], sys.argv[2]
WORK = tempfile.mkdtemp(prefix="datascope-damaged-")

QUERIES = [
    "select count(*) from snapshots where store_id='s'",
    "select count(*), count(error) from containers where store_id='s'",
    "select count(*) from ctr_properties where store_id='s'",
    "select count(*), count(error) from nodes where store_id='s'",
    "select count(*), count(error) from blocks where store_id='s'",
    "select count(*), count(error) from allocation_map where store_id='s'",
    "select count(*) from checks where store_id='s'",
    "select count(*) from edges where store_id='s'",
    "select count(*), count(f.error) from nodes n join block_fields f on f.store_id = n.store_id "
    "and f.snapshot_id = n.snapshot_id and f.block_id = n.block_id where n.store_id = 's'",
    "select count(*), count(d.error) from nodes n join node_dump d on d.store_id = n.store_id "
    "and d.snapshot_id = n.snapshot_id and d.block_id = n.block_id where n.store_id = 's'",
]

# Offsets in a node: the end of its header and its allocator's header (where
# a parent offset sent the packed code outside the block), and its first slots.
OFFSETS = [0x7b, 0xcb, 0x100]


def limit_memory():
    resource.setrlimit(resource.RLIMIT_AS, (4 << 30, 4 << 30))


def run(store, query, timeout=60):
    try:
        return subprocess.run([DATASCOPE, "-f", "csv", "open", "s=" + store, "-e", query],
                              capture_output=True, text=True, timeout=timeout, preexec_fn=limit_memory)
    except subprocess.TimeoutExpired:
        return None


failures = []


def check(store, what):
    for q in QUERIES:
        r = run(store, q)
        if r is None:
            failures.append("%s: timed out: %s" % (what, q))
        elif r.returncode not in (0, 1) or "terminate" in r.stderr or "PANIC" in r.stderr:
            failures.append("%s: exit %s: %s\n    %s" % (what, r.returncode, q, r.stderr.strip()[-300:]))


def damage(src, dst, pos, data):
    with open(src, "rb") as f:
        image = bytearray(f.read())
    image[pos:pos + len(data)] = data
    with open(dst, "wb") as f:
        f.write(image)


for kind in ("swmr-cow", "swmr-cowlite"):
    base = os.path.join(WORK, "damaged-%s.store" % kind)
    for p in (base, base + "-lock"):
        if os.path.exists(p):
            os.remove(p)
    subprocess.run([MAKE_STORE, kind, base], check=True, capture_output=True)

    # A node of each system container and a user container's root, of the
    # first snapshot that has one.
    r = run(base, "select distinct on (coalesce(system_kind, 'user')) coalesce(system_kind, 'user'), file_pos "
                  "from blocks where store_id = 's' order by coalesce(system_kind, 'user'), file_pos")
    targets = [line.split(",") for line in r.stdout.splitlines()[1:] if line]
    if len(targets) < 3:
        print("too few nodes to damage in %s: %s %s" % (kind, r.stdout, r.stderr))
        sys.exit(1)
    for what, pos in targets:
        for off in OFFSETS:
            copy = os.path.join(WORK, "damaged-%s-%s-%x.store" % (kind, what, off))
            damage(base, copy, int(pos) + off, b"\xff" * 8)
            check(copy, "%s %s node at %s +0x%x" % (kind, what, pos, off))
            os.remove(copy)
    os.remove(base)
    if os.path.exists(base + "-lock"):
        os.remove(base + "-lock")

shutil.rmtree(WORK, ignore_errors=True)
if failures:
    print("\n".join(failures))
    sys.exit(1)
print("ok")
