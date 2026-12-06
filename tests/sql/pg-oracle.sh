#!/bin/sh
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

# The PostgreSQL oracle of the SQL engine's tests (docs/sql-engine-design.md, 6.1):
# the records of the files (default: every tests/sql/slt/*.test) run in a private
# PostgreSQL server, a temporary cluster on a Unix socket, and each file rewritten
# with PostgreSQL's outcomes: a statement's ok or error, a query's values. Commit
# the rewritten files: CTest compares the engine against them without a server.
#
#   tests/sql/pg-oracle.sh [FILE...]
#
# MEMORIA_BUILD: the build directory with sqllogictest (build/dev); PGBIN: the
# directory of initdb and pg_ctl (the newest /usr/lib/postgresql/*/bin).

set -eu

here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
build=${MEMORIA_BUILD:-$root/build/dev}
slt=$build/dsl-engine/sqllogictest
if [ ! -x "$slt" ]; then
    echo "pg-oracle: no $slt (build the sqllogictest target)" >&2
    exit 2
fi
if [ -z "${PGBIN:-}" ]; then
    PGBIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | sort -V | tail -1)
fi
if [ ! -x "$PGBIN/initdb" ]; then
    echo "pg-oracle: no initdb in '$PGBIN' (set PGBIN)" >&2
    exit 2
fi

if [ $# -eq 0 ]; then
    set -- "$here"/slt/*.test
fi

tmp=$(mktemp -d)
port=${PGPORT_ORACLE:-54331}
cleanup() {
    "$PGBIN/pg_ctl" -D "$tmp/data" -m immediate stop >/dev/null 2>&1 || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

"$PGBIN/initdb" -D "$tmp/data" -U postgres -A trust --locale=C -E UTF8 >/dev/null
"$PGBIN/pg_ctl" -D "$tmp/data" -l "$tmp/log" -w \
    -o "-k $tmp -p $port -c listen_addresses='' -c TimeZone=UTC -c DateStyle=ISO,YMD -c IntervalStyle=postgres" start >/dev/null
"$PGBIN/postgres" --version

for f in "$@"; do
    "$slt" --pg "host=$tmp port=$port user=postgres" --write "$tmp/out.test" "$f"
    mv "$tmp/out.test" "$f"
done
