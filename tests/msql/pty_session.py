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

# msql on a terminal (docs/msql-design.md, M5): a pseudo-terminal, keys typed,
# the screen's text checked: prompts, a statement of two lines, history (Up),
# moves and edits (Ctrl-A, Left, Ctrl-W, Ctrl-K), Ctrl-C, Ctrl-R, Ctrl-D.
#
#   pty_session.py MSQL WORKDIR

import os
import pty
import re
import select
import sys
import time

msql, workdir = sys.argv[1], sys.argv[2]
os.makedirs(workdir, exist_ok=True)
env = dict(os.environ, MSQL_HISTORY=os.path.join(workdir, "history"), PAGER="cat", TERM="xterm", COLUMNS="100", LINES="40")

pid, fd = pty.fork()
if pid == 0:
    os.chdir(workdir)
    os.execve(msql, [msql, "-X"], env)

screen = b""


def read_until(pattern, timeout=10.0):
    """The output up to and with the pattern (a regex on the text without escapes)."""
    global screen
    end = time.time() + timeout
    while time.time() < end:
        text = re.sub(rb"\x1b\[[0-9;]*[A-Za-z]", b"", screen).replace(b"\r", b"").decode("utf-8", "replace")
        m = re.search(pattern, text, re.S)
        if m:
            screen = b""
            return text
        r, _, _ = select.select([fd], [], [], 0.1)
        if r:
            try:
                screen += os.read(fd, 65536)
            except OSError:
                break
    sys.stderr.write("timed out waiting for %r; the screen:\n%s\n" % (pattern, screen.decode("utf-8", "replace")))
    sys.exit(1)


def send(keys):
    os.write(fd, keys.encode() if isinstance(keys, str) else keys)


def check(cond, what):
    if not cond:
        sys.stderr.write("FAILED: %s\n" % what)
        sys.exit(1)


UP, LEFT = "\x1b[A", "\x1b[D"

read_until(r"memory=> $")
send("SELECT 41 + 1 AS answer;\r")
out = read_until(r"answer.*42.*\(1 row\).*memory=> $")

# Two lines: the second prompt is memory->.
send("SELECT 'a'\r")
read_until(r"memory-> $")
send("  AS x;\r")
out = read_until(r"x \n---\n a\n\(1 row\).*memory=> $")

# A string open across lines: memory'>.
send("SELECT 'one\r")
read_until(r"memory'> $")
send("two' AS s;\r")
read_until(r"one\s*\+.*two.*memory=> $")

# History: Up recalls the last statement (its lines joined); edited at its start.
send(UP + UP)
send("\x01")              # Ctrl-A
send("EXPLAIN ")
send("\r")
read_until(r"QUERY PLAN.*memory=> $")

# Ctrl-W deletes the word before, Left moves, Ctrl-K kills the rest:
# "SELECT 7 AS seven garbage" -> "SELECT 7 AS seven " -> "SELECT 7 AS " -> + "s7;".
send("SELECT 7 AS seven garbage")
send("\x17")              # Ctrl-W: "garbage"
send(LEFT * 6 + "\x0b")   # Left over "seven ", Ctrl-K: "seven "
send("s7;\r")
read_until(r"s7 \n----\n  7\n.*memory=> $")

# Ctrl-C drops the line being written.
send("SELECT 'dropped'")
send("\x03")
read_until(r"\^C\nmemory=> $")

# Transactions show in the prompt.
send("BEGIN;\r")
read_until(r"BEGIN\nmemory=\*> $")
send("SELECT nope;\r")
read_until(r"ERROR:.*memory=!> $")
send("ROLLBACK;\r")
read_until(r"ROLLBACK\nmemory=> $")

# Ctrl-R finds a statement in the history; Enter runs it.
send("\x12" + "41 +")
read_until(r"reverse-i-search")
send("\r")
read_until(r"answer.*42.*memory=> $")

# Ctrl-D on an empty line ends.
send("\x04")
read_until(r"\\q")
_, status = os.waitpid(pid, 0)
check(os.WEXITSTATUS(status) == 0, "exit status 0")

hist = open(os.path.join(workdir, "history")).read()
check("SELECT 41 + 1 AS answer;" in hist, "the history file has the statements")
check("SELECT 'a'\\n  AS x;" in hist, "a statement of two lines is one entry")
# M-R10: owner-only, as psql's (it can hold passwords); no temporary left.
check(os.stat(os.path.join(workdir, "history")).st_mode & 0o077 == 0, "the history file is readable by its owner only")
check(sorted(os.listdir(workdir)).count("history") == 1 and not any(".tmp." in n for n in os.listdir(workdir)),
      "no temporary history file is left")
print("ok")
