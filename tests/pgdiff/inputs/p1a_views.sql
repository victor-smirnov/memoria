-- P1a (docs/sql-fts-extensions-design.md): automatically updatable views
-- beyond PostgreSQL's updatable_views.sql (regress_updatable_views.sql).
CREATE TABLE t (a int PRIMARY KEY, b text, c int[] DEFAULT '{1,2}', d float8);
INSERT INTO t VALUES (1, 'one', '{1,2,3}', 0.5), (2, 'two', '{4}', 1.5), (3, 'three', NULL, 2.5);
CREATE VIEW v AS SELECT a AS x, b, c, d, upper(b) AS ub FROM t WHERE a < 10;
CREATE VIEW vv AS SELECT x, b, c FROM v WHERE x > 0 WITH CASCADED CHECK OPTION;
-- positions of a column's errors
INSERT INTO v (x, nope) VALUES (4, 'x');
INSERT INTO v (x, b) VALUES (4, 'x', 5);
INSERT INTO v (x, b, d) VALUES (4, 'x');
-- an element and a field assigned
UPDATE v SET c[2] = 20 WHERE x = 1 RETURNING *;
UPDATE vv SET c[1] = x * 100 WHERE x = 2 RETURNING *;
UPDATE t SET c[3] = 7, b = b || '!' WHERE a = 3 RETURNING *;
UPDATE v SET x = 5, x = 6;
UPDATE v SET ub = 'x';
-- the check options
INSERT INTO vv VALUES (0, 'zero');
INSERT INTO vv VALUES (11, 'eleven');
INSERT INTO vv VALUES (5, 'five') RETURNING *;
UPDATE vv SET x = -x WHERE x = 5;
-- ON CONFLICT through the views
INSERT INTO v (x, b) VALUES (1, 'uno') ON CONFLICT (x) DO UPDATE SET b = excluded.b || '/' || v.ub RETURNING *;
INSERT INTO vv (x, b) VALUES (1, 'eins') ON CONFLICT (x) DO UPDATE SET b = excluded.b WHERE vv.b <> 'x' RETURNING x, b;
INSERT INTO vv (x, b) VALUES (2, 'zwei') ON CONFLICT (x) DO NOTHING RETURNING *;
INSERT INTO vv (x, b) VALUES (1, 'x') ON CONFLICT (b) DO NOTHING;
INSERT INTO v (x, b) VALUES (1, 'x') ON CONFLICT (ub) DO NOTHING;
INSERT INTO t VALUES (20, 'twenty');
INSERT INTO v (x, b) VALUES (20, 'x') ON CONFLICT (x) DO UPDATE SET b = 'y';
SELECT * FROM t ORDER BY a;
-- what PostgreSQL reports updatable
SELECT relname, pg_relation_is_updatable(oid, false), pg_relation_is_updatable(oid, true)
  FROM pg_class WHERE relname IN ('t', 'v', 'vv') ORDER BY relname;
SELECT attname, pg_column_is_updatable('v'::regclass, attnum, false) FROM pg_attribute
  WHERE attrelid = 'v'::regclass AND attnum > 0 ORDER BY attnum;
SELECT table_name, is_updatable, is_insertable_into, check_option FROM information_schema.views
  WHERE table_name IN ('v', 'vv') ORDER BY 1;
SELECT column_name, is_updatable FROM information_schema.columns WHERE table_name = 'v' ORDER BY ordinal_position;
-- DML a view cannot take
BEGIN;
UPDATE v SET b = 'z' FROM t WHERE t.a = v.x;
ROLLBACK;
BEGIN;
DELETE FROM v USING t WHERE t.a = v.x;
ROLLBACK;
BEGIN;
MERGE INTO v USING t ON v.x = t.a WHEN MATCHED THEN DELETE;
ROLLBACK;
CREATE VIEW agg AS SELECT count(*) AS n FROM t;
MERGE INTO agg USING t ON true WHEN MATCHED THEN DELETE;
CREATE VIEW bad WITH (check_option = local) AS SELECT DISTINCT a FROM t;
ALTER VIEW v SET (check_option = bogus);
-- FOR UPDATE through a view needs UPDATE of its relation
CREATE ROLE p1a_reader;
GRANT SELECT ON v TO p1a_reader;
GRANT SELECT ON t TO p1a_reader;
SET ROLE p1a_reader;
SELECT x FROM v ORDER BY x LIMIT 1;
SELECT x FROM v ORDER BY x LIMIT 1 FOR UPDATE;
RESET ROLE;
-- PostgreSQL's trigonometric functions (float.c), the degrees' exact values
SELECT x, sind(x), cosd(x), tand(x), cotd(x) FROM (VALUES (0), (30), (45), (60), (90), (135), (-180), (270), (360), (720.5)) v(x);
SELECT x, asind(x), acosd(x), atand(x), atan2d(x, 1) FROM (VALUES (-1), (-0.5), (0), (0.5), (1)) v(x);
SELECT sin(0.5), cos(0.5), tan(0.5), cot(0.5), asin(0.5), acos(0.5), atan(0.5), atan2(1, 2);
SELECT sinh(1), cosh(1), tanh(1), asinh(1), acosh(2), atanh(0.5), atanh(1), atanh(-1);
SELECT asin(2);
SELECT acosh(0.5);
SELECT sin('Infinity'::float8);
SELECT sind('NaN'), sin(NULL), atan2(NULL, 1);
SELECT sinh(1000), cosh(-1000);
SELECT sin(1::numeric), cos(2::int);
