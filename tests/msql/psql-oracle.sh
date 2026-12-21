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

# psql as msql's oracle (docs/msql-design.md, M5): each tests/msql/*.sql run by
# psql in a private PostgreSQL server (a temporary cluster on a Unix socket),
# its stdout written to the .expected file beside it. Commit them: CTest runs
# msql on the scripts and compares (tests/msql/run.cmake).
#
#   TMPDIR=/tmp/... tests/msql/psql-oracle.sh [FILE.sql...]
#
# PGBIN: the directory of initdb and pg_ctl (the newest /usr/lib/postgresql/*/bin).

set -eu

here=$(cd "$(dirname "$0")" && pwd)
if [ -z "${PGBIN:-}" ]; then
    PGBIN=$(ls -d /usr/lib/postgresql/*/bin 2>/dev/null | sort -V | tail -1)
fi
if [ $# -eq 0 ]; then
    set -- "$here"/*.sql
fi

tmp=$(mktemp -d)
port=${PGPORT_ORACLE:-54332}
cleanup() {
    "$PGBIN/pg_ctl" -D "$tmp/data" -m immediate stop >/dev/null 2>&1 || true
    rm -rf "$tmp"
}
trap cleanup EXIT INT TERM

"$PGBIN/initdb" -D "$tmp/data" -U postgres -A trust --locale=C -E UTF8 >/dev/null
"$PGBIN/pg_ctl" -D "$tmp/data" -l "$tmp/log" -w \
    -o "-k $tmp -p $port -c listen_addresses='' -c TimeZone=UTC -c DateStyle=ISO,MDY -c IntervalStyle=postgres" start >/dev/null

for f in "$@"; do
    "$PGBIN/psql" -X -q -h "$tmp" -p "$port" -U postgres -d postgres -c "DROP SCHEMA public CASCADE; CREATE SCHEMA public" >/dev/null 2>&1 || true
    "$PGBIN/psql" -X -h "$tmp" -p "$port" -U postgres -d postgres -f "$f" > "${f%.sql}.expected" 2>/dev/null || true
    echo "$f: $(wc -l < "${f%.sql}.expected") lines from psql"
done
