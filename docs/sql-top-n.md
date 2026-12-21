# SQL: top-N sort under a LIMIT

Status: accepted 2026-12-13 (the user: «Делай top-N»).
Origin: msqld's memory measurements (docs/msqld-cache-budget-design.md, "A server's
memory"). The step after streamed results (docs/sql-streaming-results.md).

## Why

`ORDER BY ... LIMIT n` sorted its whole input: `PK::sort` kept every row in `Rows`, sorted
them all, and `PK::limit` then took n. A query for the ten newest of a million rows held a
million rows. PostgreSQL's executor passes the bound down to the sort (`ExecSetTupleBound`):
a top-N heapsort keeps n + offset rows.

## The rule

A `PK::limit` whose input is a `PK::sort` passes its bound, LIMIT + OFFSET, to the sort. The
sort keeps at most about twice the bound:

- Rows are appended while there are fewer than `max(2·bound, bound + 1024)`. At that size
  the kept rows are sorted (stable) and the first `bound` are copied to new `Rows`; the
  rest go.
- After such a trim, the last kept row is the **boundary**. A row whose keys do not order
  strictly before the boundary's is not kept. A row tied with the boundary came later, so
  it orders after the boundary, beyond the bound.
- At the end the kept rows are sorted again and the first `bound` are given.

No LIMIT (OFFSET alone), a NULL LIMIT (ALL), or a bound beyond the size type: the sort is
whole, as before. LIMIT 0 runs nothing, as before.

## Laws

- **T1.** The rows given are those of the whole sort then the limit, in the same order,
  ties included. The sort is stable: rows that tie keep their input order. A row kept
  across trims came before any row appended after it, and a stable sort of [kept, new]
  keeps that order.
- **T2.** The rows held at once are at most `max(2·bound, bound + 1024)` plus a batch's
  slack. They do not depend on the input's size.
- **T3.** NULLS FIRST/LAST, DESC, several keys, and keys that are expressions give the same
  order as the whole sort. The boundary test uses `compare` and the null rule of
  `Rows::order`.

The test is tests/unit/sql_top_n_test.cpp. It checks T1 and T3 against the whole sort
(LIMIT > the rows, LIMIT ALL, OFFSET alone, ties, nulls) on random inputs, and T2 through
the server's memory.

## Costs

A row that does not pass the boundary costs its keys' comparison and nothing else: it is
not encoded.

Probe: `sql top-N: cost probe` in tests/unit/sql_top_n_test.cpp (hidden; build/dev, -O2,
`perf stat -e instructions:u`). The input is 1M rows `(k int, s text)` of the memory store,
`ORDER BY s` with a 32-character md5 as the key. The baseline (`count(*)`, the table made)
is 27,541 M instructions.

| query | before | after |
|---|---|---|
| `ORDER BY s LIMIT 10` | 31,168 M (3627 a row over the baseline) | 27,623 M (81 a row) |
| `ORDER BY s LIMIT 1000` | 31,170 M (3628 a row) | 27,660 M (118 a row) |

The sort's buffer is gone too: max RSS went from 426 MB to 400 MB, which is the table's
size.

msqld (tests/msqld/msqld_test.py, `top_n`): 5 of 3M rows from `generate_series` with an
integer key. The server's peak grows under 24 MiB. The whole sort held 3 words a row,
about 70 MiB (an estimate).

## What it does not bound

The strings a statement computes, such as `md5(x)` or `x::text`, go to its `TextPool` and are
kept until the statement ends. `SELECT count(*) FROM (SELECT md5(x::text) FROM
generate_series(1, 2000000) x) s` peaks at +250 MiB in msqld, with no sort at all. Freeing
them per row needs every operator that keeps a value across rows (aggregates' states, a
cached subquery's value, ...) to copy it into its own storage first, as PostgreSQL's
per-tuple memory contexts require. That is part of the next step, bounded statement memory
(work_mem).

`FETCH FIRST n ROWS WITH TIES` (X-R4) is not bounded either. The rows tied with the n-th
can lie past any bound, so the sort under it sorts every row, as PostgreSQL's does
(`compute_tuples_needed` returns -1 for WITH TIES).
