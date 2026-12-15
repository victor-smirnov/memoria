# SQL: a statement's memory bounded (work_mem)

Status: accepted 2026-12-13 (the user: «Делай work_mem»). Stages W1–W5 below, all done (2026-12-13).
Origin: msqld's memory measurements (docs/msqld-cache-budget-design.md, "A server's
memory"); docs/sql-streaming-results.md and docs/sql-top-n.md were the first two steps.

## Why

A statement's memory grows with the rows it reads. Today nothing bounds it:

- **Computed strings.** Every string an expression makes (`md5(x)`, `x::text`, `a || b`)
  goes to the statement's `TextPool` and stays there until the statement ends.
  `SELECT count(*) FROM (SELECT md5(x::text) FROM generate_series(1, 2000000) x) s` peaks
  at +250 MiB with no operator keeping a row.
- **Operators that keep rows.**
  - a sort: all of its input;
  - a hash aggregate: a group per key;
  - a hash join: its inner side.

  `GROUP BY` over 1M groups took 552 MiB.

PostgreSQL bounds both:

- A per-tuple memory context is reset after each row. Operators that keep a value copy it
  into their own context.
- `work_mem` bounds each sort and hash. Past it, they spill to temporary files: an external
  merge sort, hash aggregate partitions (since PostgreSQL 13), hash join batches.

## The setting

`work_mem` is PostgreSQL's (already declared: integer kB, default 4MB, at least 64kB).

- It is read once when the statement starts and bounds each operator on its own, as in
  PostgreSQL.
- An operator's memory is the bytes of what it keeps: `Rows::bytes()` of its rows, plus
  its order vector, group states, and index.
- The temporary files are `O_TMPFILE` files in the temp directory: `TMPDIR`, else `/tmp`.
  Unlinked from creation, they leave nothing behind after a crash. *Since SS6b
  (2026-12-14, docs/session-store-design.md section 7) a spill is a `Vector<UBigInt>` of
  the session's store instead: its IO is the store's (io_uring in msqld, a fiber waiting),
  not a thread's `pwrite`/`pread`. "File" below is such a spill; the algorithms are the
  same.*

## W1: computed strings freed per row

`TextPool` becomes a stack of strings with marks:

- `mark()` is its size.
- `release(m)` drops the strings above `max(m, floor)`.
- `Pin` (RAII) raises `floor` to the current size while it lives.

**The release rule.** An operator that copies its input rows into its own storage releases
the pool to the mark it took when its run started, after each row it copied. These are the
sort, the join's inner side, the hash aggregate, and the window's input.

After a copy, the strings made since that mark are the input pipeline's for this row:

- Pass-through operators (filter, project, extend, limit, distinct, set operations) keep no
  value across rows.
- A nested run, such as a subquery or a lateral's inner side, takes its own marks above
  the outer ones. A stack never frees what an outer run made before it.

**What the rule needs** (laws, each with a test):

- **M1. A keeping operator owns its values.**
  - An aggregate's best value (min, max, Datalog's extrema) and witnesses live in the
    state's own buffer, not the pool.
  - Subquery caches already have their own pool (`SubCache::pool`).
- **M2. An operator that gives several rows for one input row pins the pool** while it
  gives them, so a release above does not free the input row's strings or the rows not
  given yet. These are:
  - the join's probe, per left row;
  - lateral, apply, bind_join, per outer row;
  - project_set (its SRF rows) and range;
  - window (its computed values) and Datalog's lookup.
- **M3. Values given upward are read before the sink returns.**
  - A consumer that keeps them copies them: `Rows::append`, `own` into a pool of its
    own, a cursor's or `step()`'s `Rows`.
  - A statement's top-level collector (DML's rows) is above every releasing operator. It
    sees only strings made after their releases, which stay until the statement ends.
  - Streaming's sink reads the row before returning.

Result: a statement's pool holds the strings of the rows in flight, not of all rows read.

## W1 as built (2026-12-13)

Pins were not needed. The release is at the producer, as in PostgreSQL, where a node
resets its per-tuple context before making its next tuple:

- **`give(sink, row, ctx)`** (engine.hpp) marks the pool, calls the sink and releases to the
  mark. Every operator that gives rows in a loop uses it: scans, index scans, VALUES, the
  worktable, a sort's output, a join's matches and its unmatched inner rows, range,
  project_set, window's output, and an external relation's rows. An aggregate releases
  after each group's row, its results included.
- **What is released** is only what the consumers made for that row during the sink call.
  An operator's own state, made before the call, stays: a join's left row and key, a
  lateral's frame, a range's counters. A pass-through operator (filter, project, limit,
  distinct, set operations) keeps nothing across its sink calls.
- **What keeps values copies them**:
  - `Rows` and `RowSet` (sorts, joins, windows, DISTINCT, set operations, a recursive
    CTE's log);
  - `SubCache::pool` (subqueries);
  - `hold()` into an `AggState`'s own buffers (min, max, Datalog's extrema and witnesses,
    long numeric sums).
- **Only SELECT, EXPLAIN and SHOW release** (`Ctx::release_rows`). DML, COPY, cursors and
  Datalog keep the old rule, all strings until the statement ends. Their collectors keep
  views of rows, and auditing them is later work.
- `TextPool` counts its strings: `deque::size()` cost about 15 instructions a call.

Tests:
- tests/unit/sql_work_mem_test.cpp checks 23 queries against `CREATE TABLE AS` of the same
  query, both by `step()` and by `stream()`. CREATE TABLE AS releases nothing. The queries
  cover every operator above, with computed strings and long numerics. Under ASan, no
  read after a release.
- msqld: `md5` over 2M rows peaks under 24 MiB, where it took +250 MiB.

Costs (perf stat, the streaming probe: 1M rows read by `stream()`): 1728 instructions a
row, against 1691 before. About 12 are the SELECT's mark and release. The remaining 25 also
appear in the probe's INSERT phase, which W1 does not change: they are code layout.

## W2: accounting

`Ctx::work_mem` is set from the setting at the statement's start. A keeping operator checks
its bytes against it every 1024 rows appended (an operator's `bytes()` is a sum over
batches). The check costs nothing below the bound.

## W3: an external sort

Past `work_mem`, a sort's rows are sorted (stable) and written as a **run**. Rows go
through `RowCodec`:
- a null bitmap;
- a fixed word for booleans, integers and floats;
- the cells of numerics and intervals;
- a length-prefixed string.

The buffer is then cleared. At the end the rows left are the last run, kept in memory, and
the runs are merged k-way by a heap.

- Ties go to the run with the lower number, which came earlier in the input, so the sort
  stays stable (T1 of docs/sql-top-n.md).
- A run's reader keeps one row's bytes; its strings view them until the next row.
- More runs than `MERGE_WAYS` (64) are merged in passes, so the number of open readers
  stays bounded. A pass merges every run once, 64 at a time in their order, into a new
  file, and the old file is freed (T-R6, docs/session-store-review.md; it used to merge
  the oldest 64 into one run at the front, again and again, so its writes grew as the
  square of the runs).

Top-N (docs/sql-top-n.md): a bound whose kept rows fit in `work_mem` stays in memory. One
that does not fit gives up trimming and sorts externally. Its output is still cut at the
bound.

## W2 + W3 as built (2026-12-13)

- `Ctx::work_mem` is read from the session's `work_mem` when a statement runs; the default
  is 4MB, as in PostgreSQL. `setting_integer` parses a setting's text, as SET keeps it.
- lib/spill.hpp:
  - `RowCodec`: the words of `Rows`' layout, with a string's or a long numeric's slot
    holding its offset and length in the bytes after them.
  - `SpillFile`: `O_TMPFILE` in `TMPDIR`, else /tmp, with a 64 KiB write buffer and
    `pread` reads.
  - `SpillReader`: a run's rows in order, through a 64 KiB buffer.
- `run_sort` checks `Rows::bytes()` plus its order vector every 1024 rows.
  - Past work_mem, a top-N trims first. If that is still over, it gives up the bound.
  - The rows are sorted and written as a run.
  - The merge is a heap over the runs plus the rows left in memory, which go last. Ties
    go to the lower source.
  - Past 63 runs, merge passes: every 64 runs into one, in a new file (T-R6).
- A `Rows` batch is about 64 KB of words, so at 64kB a run is 1024 rows.

Tests: tests/unit/sql_work_mem_test.cpp, W3. 80,000 rows, 8 queries (ties, NULLS
FIRST/LAST, NaN, long numerics, computed keys, GROUP BY, a bound that does not fit, one
that does, a join), each at 64kB against 1GB:
- The rows are equal, by `stream()` and by `step()`.
- At 64kB the sort spilled: a file is open while the rows are given.
- A merge pass ran: 78 runs became 15.
- The files are closed after each query, after an error and after a sink that stops (W-L4).

msqld (`top_n`): a sort of 3M rows at 4MB peaks at +15 MiB, against +261 MiB at 1GB. It
also takes less time, 6.0 s against 9.2 s: the runs fit the caches.

Costs (perf stat, the top-N probe over 1M rows of the memory store):

| query | in memory | at 4MB |
|---|---|---|
| `ORDER BY s`, all rows read | 32,193 M | 32,984 M (+790 a row; the file in /tmp; max RSS 422 MB, was 472) |
| `ORDER BY s LIMIT 10` | 27,623 M | 27,671 M (+48 a row: W1's marks, the work_mem check) |

## W4: hash aggregate spill

Past `work_mem`, the aggregate makes no new groups:
- A row of an existing group is accumulated as before.
- A row of a new group is written, as its input row, to one of 32 partitions, chosen by
  bits of its key's hash.

At the end:
1. The groups in memory are given.
2. Each partition is aggregated on its own, as an input of its own, with the next bits of
   the hash. A partition that spills again partitions further.

Aggregates with ORDER BY, DISTINCT aggregates and Datalog's aggregates work unchanged: a
partition's rows are raw input rows, and every group lives in exactly one partition.

The order of groups without ORDER BY changes only when the aggregate spills. SQL gives no
order there, and PostgreSQL's hash aggregate gives none either.

## W4 as built (2026-12-13)

`run_aggregate` (exec.cpp) takes its input as a function: the plan's input, or a
partition's reader.
- Every 1024 input rows it checks its bytes: the groups' `Rows`, 16 bytes a group of
  index, `states.capacity() × sizeof(AggState)`, the ordered aggregates' `Rows` and the
  DISTINCT sets.
- Past work_mem it stops inserting. A row whose group is new goes to partition
  `hash >> (59 − 5·depth) & 31`, a lazily created `SpillFile`. It is written as its input
  row through `RowCodec`.
- After its groups are given and freed, each partition is aggregated by
  `run_aggregate(depth + 1)`. Past depth 6 it stays in memory.
- An aggregate without GROUP BY has one group and never spills. `SELECT DISTINCT` is
  `PK::distinct`, a `RowSet`, and is not bounded yet (listed below).

Tests: tests/unit/sql_work_mem_test.cpp, W4. 80,000 rows, 6 queries:
- count, sums of long numerics, min/max of text, avg, bool_and;
- `count(DISTINCT)`, `string_agg ... ORDER BY`, `array_agg(DISTINCT ... ORDER BY)`;
- FILTER, json_agg, stddev, variance, HAVING.

Each query at 64kB is compared with 1GB as multisets. Partitions spilled at depth 0 and
depth 1, and the files are closed.

msqld (`top_n`): 1M groups over 2M rows peak at +20 MiB at 4MB, against +898 MiB at 1GB
(an `AggState` is some 400 bytes), and run in 3.5 s, against 4.1 s. The 20 MiB are
`states`' doubling past the check, plus 32 partition buffers of 64 KiB a level.

## W5: hash join batches

Past `work_mem` while the inner side is built, the join becomes a grace hash join:
1. The inner rows built so far, and the rest, go to P partitions (32) by bits of their
   key's hash.
2. The outer rows go to the same partitions.
3. Each pair of partitions is joined in memory, recursing on a pair whose inner side spills
   again, up to a depth of 4. Past that depth the pair is joined in memory.

Rows with a NULL key never match:
- An outer row's (LEFT, FULL) is given with NULLs as it is read.
- An inner row's (RIGHT, FULL) goes to partition 0 and comes out unmatched.

A join without hash keys (a nested loop over its inner side) keeps its inner side in
memory up to work_mem; past it, since SS4d (docs/session-store-design.md 5.3.1), the inner
rows are in a spill and the outer rows are joined to them in blocks.

## W5 as built (2026-12-13)

`run_hash_join` (exec.cpp) takes both sides as functions, as `run_aggregate` does.
- A keyed join checks its inner side's bytes every 1024 rows built: `Rows::bytes()` plus
  16 bytes a row of index.
- Past work_mem, the inner rows built so far, and the rest, go to 32 partitions by
  `hash >> (59 − 5·depth) & 31`, as their input rows.
  - A NULL key goes to partition 0 for RIGHT and FULL joins, so it comes out unmatched.
    Otherwise it is dropped.
- The outer rows then go to the same partitions.
  - An outer row with a NULL key is given at once with NULLs for LEFT and FULL joins.
- Each pair is joined by `run_hash_join(depth + 1)`.
  - A pair with no inner rows is skipped unless outer rows are kept; likewise for no outer
    rows unless inner rows are kept.
  - Past depth 4 a pair is joined in memory. A key with more rows than a batch holds ends
    there.
- A join without hash keys keeps its inner side in memory.

Tests: tests/unit/sql_work_mem_test.cpp, W5. 30,000 against 60,000 rows with NULL keys on
both sides and a skewed key (a twentieth of the inner rows). 8 queries:
- INNER, LEFT, RIGHT, FULL;
- FULL with an ON condition beyond the keys;
- computed keys, two keys, text keys.

Each query at 64kB is compared with 1GB as multisets. Spills reached depths 0–3; the skewed
key was joined in memory at depth 4. The files were closed. All of W1–W5 is clean under
ASan.

msqld (`top_n`): an inner side of 2M rows peaks at +23 MiB at 4MB, against +235 MiB at
1GB, in 4.7 s against 4.5 s.

Costs: a join under work_mem adds a counter's increment and compare for each inner row, and
nothing for outer rows. No instruction counts were taken for it.

## Not bounded yet

These are listed in this document and in `msql_caches`' documentation (DISTINCT, UNION,
INTERSECT and EXCEPT's sets are bounded since SS4a and SS4b, a window's input when its
functions share PARTITION BY keys since SS4c, a recursive CTE's iterations and a cursor's
rows since SS6d, a join's inner side without hash keys since SS4d, ordered aggregates' rows
since SS4f, subquery caches and IN's sets since SS4e, a window's input without common
PARTITION BY keys since SS4g, docs/session-store-design.md):
- a window function's partition when the function needs the rows after a row (`ntile`,
  `percent_rank`, `cume_dist`, `lead`, `first_value`, `last_value`, `nth_value`, frames
  reaching FOLLOWING rows), and a running aggregate's peer group in RANGE or GROUPS mode;
- a large IN set's Bloom filter: 1.25 bytes a value; a RIGHT or FULL nested loop's matches
  past work_mem: a bit an inner row (SS4d);
- a row value's IN subquery's rows with NULLs;
- a single group's `string_agg`, `array_agg` and json aggregates: the value being made, up
  to PostgreSQL's 1 GB (54000);

Bounded since T-R6 (docs/session-store-review.md): a hash join's partition that its levels
do not split (one key's rows past work_mem) is joined by SS4d's block nested loop with its
keys compared. A DISTINCT aggregate whose result does not depend on order keeps its
(group, value) set up to a share of work_mem; past it, the values not in the set go to a
spill, made distinct by `run_distinct` after the input. The others are sorted (SS4f) with
their duplicates skipped.

## Laws and tests

- **W-L1.** With `work_mem = 64kB`, every query of tests/sql (slt) and the PostgreSQL
  regress corpus gives the result it gives with 1GB. The order is compared only where the
  query gives one. Run as a ctest label `workmem`.
- **W-L2.** The rows of a sort, aggregate and join that spill are those of the same
  statement in memory: random inputs, ties, nulls, every join kind, ordered and DISTINCT
  aggregates.
- **W-L3.** msqld's peak for `md5` over 2M rows, `ORDER BY` over 3M rows, `GROUP BY` over
  1M groups and a join over a 2M-row inner side stays under work_mem plus a constant.
- **W-L4.** Temporary files are gone after the statement, after its error and after a
  cancel: the process's fds and the directory are checked. Since SS6b: the session's
  spills alive are none (`Database::spills_alive()`, SS-L6).

## Stages

| stage | content |
|---|---|
| W1 | TextPool marks, pins, owned aggregate values; the releases |
| W2 + W3 | the setting read, accounting, RowCodec, temp files, external sort |
| W4 | hash aggregate spill |
| W5 | hash join batches |

Each stage gives instruction counts before and after (perf stat), and memory peaks on
msqld.
