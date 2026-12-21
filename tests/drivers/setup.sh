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

# The stock PostgreSQL drivers msqld is tested with (docs/msql-design.md, M-e),
# fetched once into DIR (the build directory's `drivers`): CTest's driver
# tests use them when they are there and are skipped when not.
#
#   tests/drivers/setup.sh build/dev/drivers
#
# Pinned versions: Python's psycopg 3 (over the system's libpq) and asyncpg
# (a protocol of its own, binary formats), node-postgres, pg-boss (a job queue
# over node-postgres, docs/sql-pgboss-design.md PB6), pgjdbc.

set -eu
DIR=${1:?usage: setup.sh DIR}
PSYCOPG=3.3.9
ASYNCPG=0.32.0
NODE_PG=8.23.1
PG_BOSS=12.43.0
PGJDBC=42.7.15

mkdir -p "$DIR"
DIR=$(cd "$DIR" && pwd)

python3 -m venv "$DIR/python"
"$DIR/python/bin/pip" install --quiet "psycopg==$PSYCOPG" "asyncpg==$ASYNCPG"

mkdir -p "$DIR/node"
(cd "$DIR/node" && npm init -y >/dev/null && npm install --silent --no-audit --no-fund "pg@$NODE_PG" "pg-boss@$PG_BOSS")

mkdir -p "$DIR/java"
curl -sSfL -o "$DIR/java/postgresql.jar" "https://repo1.maven.org/maven2/org/postgresql/postgresql/$PGJDBC/postgresql-$PGJDBC.jar"

echo "drivers in $DIR: psycopg $PSYCOPG, asyncpg $ASYNCPG, pg $NODE_PG, pg-boss $PG_BOSS, pgjdbc $PGJDBC"
