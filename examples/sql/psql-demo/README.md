# msqld with psql

Memoria's SQL engine served by `msqld` over PostgreSQL's wire protocol, used from
PostgreSQL's own `psql`. `demo.sh` starts msqld on a database file, runs `demo.sql`
through psql, stops msqld, starts it again on the same file and runs `after_restart.sql`:
the data written before the stop are there.

```
ninja msqld                                   # in build/dev
examples/sql/psql-demo/demo.sh                # the transcript to stdout
examples/sql/psql-demo/demo.sh --expect examples/sql/psql-demo/expected.txt
```

What it shows: `\dt` and `\d` (psql's catalog queries), joins and aggregates, ordered and
filtered aggregates, window functions, a recursive CTE, arrays and `generate_series`,
`EXPLAIN`, an upsert with `RETURNING`, errors with their SQLSTATE, DETAIL and position,
savepoints, an aborted transaction, cursors, `PREPARE` / `EXECUTE`, notices, psql's
variables, `\x` and csv output, and one writer at a time (a second session reads the
committed rows at once; its write waits at most `lock_timeout`).

ctest runs it as `example.psql_demo` (label `examples`) when psql is installed; a change
of the transcript is a change of what a psql user sees: check it, then copy the new
transcript to `expected.txt`.
