-- G3c (docs/sql-pg-gaps-design.md): composite types.
CREATE TYPE pt AS (x int, y int);
CREATE TYPE item AS (name text, p pt, tags text[]);
CREATE TYPE empty AS ();
CREATE TYPE bad AS (a int, a text);
CREATE TYPE bad AS (a nosuchtype);
CREATE TYPE pt AS (z int);
-- values
SELECT '(1,2)'::pt, ROW(3,4)::pt, pg_typeof('(1,2)'::pt);
SELECT ('(1,2)'::pt).x, ('(5,6)'::pt).*;
SELECT '(a,"(1,2)","{x,y}")'::item;
SELECT (('(a,"(1,2)","{x,y}")'::item).p).y;
SELECT ('(a,"(1,2)","{x,y}")'::item).tags[2];
SELECT '( 1 , 2 )'::pt, '(,)'::pt, '(,)'::pt IS NULL, ROW(NULL, NULL)::pt IS NULL;
SELECT '(1)'::pt;
SELECT '(1,2,3)'::pt;
SELECT 'x'::pt;
SELECT '(1,2)x'::pt;
SELECT '(a,2)'::pt;
SELECT ROW(1,2,3)::pt;
SELECT ROW('a','b')::pt;
SELECT ROW(1.7, '2')::pt;
SELECT ('(1,2)'::pt).z;
SELECT ROW(1,2)::pt = '(1,2)'::pt, ROW(1,2)::pt < ROW(1,3)::pt;
SELECT row_to_json('(a,"(1,2)","{x,y}")'::item);
SELECT ('(1,2)'::text)::pt;
-- columns
CREATE TABLE t (id int, p pt, ps pt[], i item);
INSERT INTO t VALUES (1, '(1,2)', ARRAY['(1,1)'::pt, '(2,2)'], NULL), (2, ROW(5,6), NULL, ROW('b', ROW(7,8), '{}')), (3, NULL, '{"(7,8)"}', NULL);
SELECT * FROM t ORDER BY id;
SELECT id, (p).x + (p).y AS s FROM t ORDER BY id;
SELECT id FROM t WHERE p = ROW(5,6)::pt;
SELECT id, p FROM t ORDER BY p NULLS FIRST;
SELECT (i).p.x, ((i).p).* FROM t WHERE id = 2;
UPDATE t SET p.x = 10 WHERE id = 1;
UPDATE t SET p.x = 11, p.y = 12 WHERE id = 3;
UPDATE t SET p.z = 1;
UPDATE t SET id.x = 1;
UPDATE t SET p.x = 'a';
SELECT id, p FROM t ORDER BY id;
SELECT ps[2], (ps[1]).y FROM t WHERE id = 1;
INSERT INTO t (id, p) VALUES (4, '(1,2,3)');
SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 ORDER BY attnum;
SELECT typname, typtype, typcategory, typrelid <> 0 AS has_rel FROM pg_type WHERE typname IN ('pt', '_pt', 'item') ORDER BY 1;
SELECT a.attname, format_type(a.atttypid, a.atttypmod) FROM pg_type ty JOIN pg_attribute a ON a.attrelid = ty.typrelid
  WHERE ty.typname = 'item' AND a.attnum > 0 ORDER BY a.attnum;
SELECT relkind, relnatts FROM pg_class WHERE relname = 'item';
SELECT 'item'::regtype, 'pt[]'::regtype;
-- DROP
DROP TYPE pt;
DROP TYPE item;
DROP TABLE t;
DROP TYPE pt;
DROP TYPE item, pt, empty;
