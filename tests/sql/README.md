# The SQL engine's tests

`slt/*.test` are records of [sqllogictest](https://sqlite.org/sqllogictest)'s format,
run by the `sqllogictest` tool (dsl-engine/tools/sqllogictest.cpp), one CTest test a
file, label `sql` (docs/sql-engine-design.md, 6.1).

The expected outcomes are PostgreSQL's: `pg-oracle.sh` runs the files in a private
PostgreSQL server (a temporary cluster on a Unix socket, the C locale) and rewrites
them with what it answers. The files here were written by PostgreSQL 18.7. A change
of a file's SQL is followed by the oracle's run and the rewritten file committed.

- `select1.test` .. `select5.test`: SQLite's corpus, `test/select*.test` of
  [sqllogictest](https://github.com/gregrahn/sqllogictest) (a copy of D. Richard
  Hipp's; `COPYRIGHT.md`). PostgreSQL's outcomes are SQLite's on every record.
- `index-<kind>-<rows>-<n>.test`: one file of each kind of `test/index`
  (`<kind>/<rows>/slt_good_<n>.test`), the smallest. `index-view-10000-0.test`
  differs from SQLite's on 30 records: PostgreSQL refuses to drop a view that
  another view reads (2BP01).
- `features.test`: Memoria's own records of what the corpus does not reach: outer
  joins, recursive CTEs, INTERSECT and EXCEPT, DISTINCT ON, transactions, NULLs,
  the numeric and float texts, the errors.
- `q6.test`: stage Q6's records (window functions, ...), written by PostgreSQL 19.0.

Records under `skipif postgresql` or `onlyif <another database>` are not run (the
corpus' records of MySQL and others). Values are formatted from PostgreSQL's text
of each value by the record's type letter, as sqllogictest does: `I` an integer, `R`
three decimals, `T` the text; above the hash threshold (8 unless a file sets one) a
query's values are the MD5 of their lines.
