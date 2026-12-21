#!/usr/bin/env bash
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

# msqld + psql (examples/sql/psql-demo/README.md): msqld serves a database in a
# file, PostgreSQL's psql runs demo.sql against it; msqld is stopped, started
# again on the file, and psql runs after_restart.sql. The transcript goes to
# stdout (psql's echo of its input, its output and its errors, in order).
#
#   demo.sh [--msqld PATH] [--psql PATH] [--dir DIR] [--expect FILE]
#
#   --msqld   default: build/dev/dsl-engine/msqld of this repository
#   --psql    default: psql from PATH
#   --dir     where the database file goes (default: a new temporary directory)
#   --expect  compare the transcript with FILE; exit 1 when they differ

set -euo pipefail

here="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
msqld="$here/../../../build/dev/dsl-engine/msqld"
psql="$(command -v psql || true)"
dir=""
expect=""
while [ $# -gt 0 ]; do
    case "$1" in
        --msqld) msqld="$2"; shift 2 ;;
        --psql) psql="$2"; shift 2 ;;
        --dir) dir="$2"; shift 2 ;;
        --expect) expect="$2"; shift 2 ;;
        *) echo "demo.sh: unknown argument $1" >&2; exit 2 ;;
    esac
done
[ -x "$msqld" ] || { echo "demo.sh: no msqld at $msqld (build it: ninja msqld)" >&2; exit 2; }
[ -n "$psql" ] && [ -x "$psql" ] || { echo "demo.sh: no psql (install postgresql-client, or --psql PATH)" >&2; exit 2; }
if [ -z "$dir" ]; then
    dir="$(mktemp -d)"
fi
mkdir -p "$dir"
rm -f "$dir/demo.mdb"

# psql's connection by the environment, as for any PostgreSQL server; the
# demo's \! commands start psql the same way. No password: msqld without
# --passwords trusts a loopback address; the user `demo` is msqld's bootstrap
# superuser (--superuser demo; another user that is no role is refused).
export PGHOST=127.0.0.1 PGUSER=demo PGDATABASE=demo PGSSLMODE=disable PGCONNECT_TIMEOUT=10
unset PGSERVICE PGPASSWORD PGOPTIONS
export PATH="$(dirname "$psql"):$PATH"

msqld_pid=""
start_msqld() {
    # Port 0: a free port; msqld's first line names it. The memory store: the
    # demo shows savepoints (an OLTP store, msqld's default, has none).
    coproc MSQLD { exec "$msqld" --db "$dir/demo.mdb" --store memory --superuser demo --listen 127.0.0.1:0 2>>"$dir/msqld.log"; }
    msqld_pid=$MSQLD_PID
    local line
    read -r line <&"${MSQLD[0]}"
    local port=${line#*127.0.0.1:}
    export PGPORT=${port%%,*}
}
stop_msqld() {
    # SIGTERM: msqld writes the database to its file and ends.
    kill -TERM "$msqld_pid"
    wait "$msqld_pid" || true
}
trap '[ -n "$msqld_pid" ] && kill -TERM "$msqld_pid" 2>/dev/null || true' EXIT

run() {
    echo "==== psql -f $1"
    (cd "$here" && psql -X -a -f "$1" 2>&1)
}

transcript() {
    start_msqld
    run demo.sql
    stop_msqld
    echo
    echo "==== msqld stopped and started again on the same file"
    start_msqld
    run after_restart.sql
    stop_msqld
    msqld_pid=""
}

if [ -n "$expect" ]; then
    transcript > "$dir/transcript.txt"
    if ! diff -u "$expect" "$dir/transcript.txt"; then
        echo "demo.sh: the transcript differs from $expect (it is $dir/transcript.txt)" >&2
        exit 1
    fi
    echo "ok"
else
    transcript
fi
