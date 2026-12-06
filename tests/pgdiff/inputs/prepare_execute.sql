-- PREPARE, EXECUTE, DEALLOCATE and the protocol's named statements (one namespace),
-- compared with PostgreSQL (docs/sql-testing-plan.md, V0).
CREATE TABLE t(id int PRIMARY KEY, v text, d date);
PREPARE ins(int, text) AS INSERT INTO t VALUES ($1, $2, '2026-01-01');
EXECUTE ins(1, 'a');
EXECUTE ins(2, 'b');
EXECUTE ins('3', 'c');
PREPARE q AS SELECT id, v FROM t WHERE id >= $1 ORDER BY id;
EXECUTE q(2);
EXECUTE q(1);
PREPARE q AS SELECT 1;
EXECUTE nosuch;
EXECUTE q;
EXECUTE q(1, 2);
EXECUTE q('x');
PREPARE up AS UPDATE t SET v = $2 WHERE id = $1 RETURNING *;
EXECUTE up(1, 'z');
PREPARE dd AS INSERT INTO t VALUES ($1, 'x', $2);
EXECUTE dd(9, '2026-02-02');
SELECT * FROM t ORDER BY id;
DEALLOCATE q;
EXECUTE q(1);
DEALLOCATE nosuch;
DEALLOCATE ALL;
EXECUTE ins(5, 'e');
PREPARE bad AS SELECT nosuch;
PREPARE e2 AS SELECT $1::int + 1;
EXECUTE e2(41);
PREPARE p3 (int) AS SELECT $1;
EXECUTE p3(1+2*3);
EXECUTE p3(1.7);
PREPARE a1(int, text) AS SELECT $1 AS n, $2 AS s;
PREPARE a2 AS INSERT INTO t VALUES ($1, $2, $3);
SELECT name, statement, parameter_types, result_types, from_sql FROM pg_prepared_statements ORDER BY name;
-- The protocol's named statements and PREPARE's: one namespace.
SELECT $1::int * 2 AS twice \parse proto1
EXECUTE proto1(21);
PREPARE proto1 AS SELECT 1;
\bind_named a1 7 seven \g
SELECT $1::int \parse a1
SELECT name, from_sql FROM pg_prepared_statements ORDER BY name;
DEALLOCATE proto1;
\bind_named proto1 1 \g
\close_prepared a1
EXECUTE a1(1, 'x');
DEALLOCATE ALL;
SELECT count(*) FROM pg_prepared_statements;
-- PREPARE survives a rollback; an error in it aborts the transaction.
BEGIN;
PREPARE inside AS SELECT 42;
ROLLBACK;
EXECUTE inside;
BEGIN;
PREPARE broken AS SELECT * FROM nosuch;
EXECUTE inside;
ROLLBACK;
PREPARE r1 AS SELECT id FROM t WHERE v = $1;
EXECUTE r1('z');
ALTER TABLE t ADD COLUMN extra int;
PREPARE all_cols AS SELECT * FROM t WHERE id = 1;
EXECUTE all_cols;
EXECUTE r1('z');
EXPLAIN EXECUTE r1('z');
CREATE TABLE copy AS EXECUTE r1('z');
