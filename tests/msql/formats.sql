-- msql's outputs against psql's (tests/msql/psql-oracle.sh writes formats.expected
-- with psql; CTest runs msql on this and compares its stdout).
CREATE TABLE t(id integer PRIMARY KEY, name text, price numeric(10,2), ok boolean, d date, f float8, b bytea, iv interval, ts timestamp);
INSERT INTO t VALUES
  (1, 'one', 1.5, true, '2026-01-01', 0.5, '\x0102', '1 day 02:00:00', '2026-12-05 10:11:12'),
  (22, 'two
lines', NULL, false, NULL, -1e10, NULL, '-3 mons', NULL),
  (333, NULL, -3.25, NULL, '2026-12-05', NULL, '\x', '00:00:01.5', '2000-01-01 00:00:00'),
  (4444, 'Ünïcödé 日本語', 1000000.00, true, '1999-12-31', 1.25e-5, '\xdeadbeef', '1 year', '2026-01-01 00:00:00.123456');
SELECT * FROM t ORDER BY id;
SELECT id, name FROM t WHERE id > 10000;
SELECT 1 AS "A", 'x' AS "Very Long Column Header", NULL AS n;
SELECT name, length(name) AS len FROM t ORDER BY id;
UPDATE t SET ok = NOT ok WHERE id < 100 RETURNING id, ok;
DELETE FROM t WHERE id = 333;
INSERT INTO t(id, name) VALUES (5, 'five') RETURNING id;
CREATE TABLE t2 AS SELECT id, name FROM t;
CREATE INDEX t2_name ON t2(name);
CREATE VIEW v AS SELECT id FROM t2;
BEGIN;
SAVEPOINT a;
INSERT INTO t2 VALUES (6, 'six');
ROLLBACK TO SAVEPOINT a;
RELEASE a;
COMMIT;
BEGIN;
SELECT nonexistent FROM t2;
COMMIT;
TRUNCATE t2;
ALTER TABLE t2 ADD COLUMN z integer;
ALTER TABLE t2 RENAME TO t3;
SET search_path TO public;
SHOW search_path;
\pset null '(null)'
SELECT id, price FROM t ORDER BY id;
\pset null ''
\x
SELECT id, name, price FROM t ORDER BY id;
SELECT id FROM t WHERE false;
\x
\t
SELECT id, name FROM t ORDER BY id;
\t
\a
SELECT id, name FROM t ORDER BY id;
\pset fieldsep ';'
SELECT id, name FROM t ORDER BY id;
\a
\pset format csv
SELECT id, name, price FROM t ORDER BY id;
\pset format aligned
SELECT count(*) AS n, sum(price) AS total FROM t;
DROP VIEW v;
DROP TABLE t3;
DROP TABLE t;
-- Control characters in aligned output (pg_wcsformat): a tab to the next
-- multiple of 8 columns, \r and others escaped (V4).
SELECT 'a' || chr(10) || 'b' || chr(9) || 'c' AS x, E'tab\there' AS y, E'cr\rx' AS z, chr(1) AS w;
\x on
SELECT E'tab\there' AS y, chr(127) AS w;
\x off
