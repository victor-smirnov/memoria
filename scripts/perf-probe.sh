#!/bin/bash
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

# A probe's instructions by perf stat's counters (instructions:u), counted
# around sql_bench's q_run only (its MEMORIA_PERF_CTL / MEMORIA_PERF_ACK: perf
# stat --delay=-1 --control), as callgrind's --toggle-collect=*q_run* counts:
# the median of RUNS runs and their spread. Callgrind then says where a
# difference is (docs/packed-performance.md).
#
# usage: scripts/perf-probe.sh BENCH PROBE [ROWS=100000] [RUNS=5]
#   e.g. scripts/perf-probe.sh build/release/benchmarks/sql_bench insert

set -euo pipefail
bench=$1
probe=$2
rows=${3:-100000}
runs=${4:-5}

dir=$(mktemp -d)
trap 'rm -rf "$dir"' EXIT
mkfifo "$dir/ctl" "$dir/ack"

counts=()
for ((i = 0; i < runs; i++)); do
    out=$(MEMORIA_PERF_CTL="$dir/ctl" MEMORIA_PERF_ACK="$dir/ack" \
          perf stat -x, -e instructions:u --delay=-1 --control "fifo:$dir/ctl,$dir/ack" \
          -o "$dir/stat" -- "$bench" "$rows" "$probe" > /dev/null 2> "$dir/err" \
          && grep instructions "$dir/stat" | cut -d, -f1) || { grep -v "^Events" "$dir/err" >&2; exit 1; }
    if [[ -z "$out" || "$out" == "<not counted>" ]]; then
        echo "$probe: no count (perf_event_paranoid, or the probe's name)" >&2
        exit 1
    fi
    counts+=("$out")
done

printf '%s\n' "${counts[@]}" | sort -n | awk -v probe="$probe" '
    { v[NR] = $1 }
    END {
        med = (NR % 2) ? v[(NR + 1) / 2] : (v[NR / 2] + v[NR / 2 + 1]) / 2
        printf "%s %.0f (%.2f M; spread %.3f %%, %d runs)\n", probe, med, med / 1e6, (v[NR] - v[1]) * 100 / med, NR
    }'
