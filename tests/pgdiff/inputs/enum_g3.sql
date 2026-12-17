-- G3a (docs/sql-pg-gaps-design.md): enum types.
CREATE TYPE rainbow AS ENUM ('red', 'orange', 'yellow', 'green', 'blue', 'purple');
SELECT enumlabel, enumsortorder FROM pg_enum WHERE enumtypid = 'rainbow'::regtype ORDER BY 2;
SELECT typname, typtype, typcategory, typlen FROM pg_type WHERE typname IN ('rainbow', '_rainbow') ORDER BY 1;
SELECT 'red'::rainbow, 'green'::rainbow < 'blue'::rainbow, 'purple'::rainbow > 'red';
SELECT 'mauve'::rainbow;
SELECT 'red '::rainbow;
CREATE TYPE empty_e AS ENUM ();
SELECT enum_first(NULL::empty_e);
CREATE TYPE dup AS ENUM ('a', 'b', 'a');
CREATE TYPE rainbow AS ENUM ('x');
CREATE TABLE t (id int PRIMARY KEY, c rainbow);
INSERT INTO t VALUES (1, 'blue'), (2, 'red'), (3, 'green'), (4, NULL), (5, 'red');
INSERT INTO t VALUES (6, 'pink');
SELECT * FROM t ORDER BY c, id;
SELECT * FROM t ORDER BY c DESC NULLS LAST, id;
SELECT c, count(*) FROM t GROUP BY c ORDER BY c;
SELECT DISTINCT c FROM t ORDER BY 1;
SELECT min(c), max(c) FROM t;
SELECT id FROM t WHERE c IN ('red', 'blue') ORDER BY id;
SELECT id FROM t WHERE c BETWEEN 'orange' AND 'blue' ORDER BY id;
SELECT id, CASE WHEN c = 'red' THEN 'r' ELSE 'x' END FROM t ORDER BY id;
SELECT c::text || '!' FROM t WHERE id = 1;
SELECT 'green'::text::rainbow;
SELECT c FROM t WHERE c = 'red'::text;
SELECT pg_typeof(c), pg_typeof(c::text) FROM t WHERE id = 1;
SELECT format_type('rainbow'::regtype, NULL), format_type('_rainbow'::regtype, NULL), 'rainbow[]'::regtype;
CREATE INDEX t_c ON t (c);
SELECT id FROM t WHERE c > 'yellow' ORDER BY id;
CREATE UNIQUE INDEX t_cu ON t (c);
DELETE FROM t WHERE id = 5;
CREATE UNIQUE INDEX t_cu ON t (c);
INSERT INTO t VALUES (7, 'red');
-- functions
SELECT enum_first(NULL::rainbow), enum_last(NULL::rainbow), enum_last('red'::rainbow);
SELECT enum_range(NULL::rainbow);
SELECT enum_range('orange'::rainbow, 'green'::rainbow);
SELECT enum_range(NULL, 'green'::rainbow);
SELECT enum_range('orange'::rainbow, NULL);
SELECT enum_range('green'::rainbow, 'orange'::rainbow);
SELECT enum_first(1);
SELECT enum_first('red');
-- arrays
SELECT ARRAY['red', 'blue']::rainbow[];
SELECT ('{red,green}'::rainbow[])[2];
SELECT 'blue'::rainbow = ANY ('{red,blue}'::rainbow[]);
CREATE TABLE ta (a rainbow[]);
INSERT INTO ta VALUES ('{red,blue}'), (ARRAY['green'::rainbow]);
SELECT a, a[1] FROM ta ORDER BY a;
-- ADD VALUE
ALTER TYPE rainbow ADD VALUE 'indigo' BEFORE 'purple';
ALTER TYPE rainbow ADD VALUE 'infrared' BEFORE 'red';
ALTER TYPE rainbow ADD VALUE 'ultraviolet';
ALTER TYPE rainbow ADD VALUE 'teal' AFTER 'green';
ALTER TYPE rainbow ADD VALUE 'red';
ALTER TYPE rainbow ADD VALUE IF NOT EXISTS 'red';
ALTER TYPE rainbow ADD VALUE 'x' BEFORE 'nosuch';
ALTER TYPE nosuch ADD VALUE 'x';
SELECT enumlabel, enumsortorder FROM pg_enum WHERE enumtypid = 'rainbow'::regtype ORDER BY 2;
SELECT enum_range(NULL::rainbow);
INSERT INTO t VALUES (8, 'teal'), (9, 'infrared');
SELECT * FROM t ORDER BY c, id;
SELECT id FROM t WHERE c > 'green' AND c < 'blue';
-- RENAME VALUE
CREATE TYPE planet AS ENUM ('mercury', 'venus', 'earth');
ALTER TYPE planet RENAME VALUE 'earth' TO 'terra';
ALTER TYPE planet RENAME VALUE 'mars' TO 'x';
ALTER TYPE planet RENAME VALUE 'venus' TO 'terra';
SELECT enum_range(NULL::planet);
-- two enums are not comparable
SELECT 'red'::rainbow = 'venus'::planet;
SELECT 'red'::rainbow = 'red'::text;
-- schemas
CREATE SCHEMA s;
CREATE TYPE s.color AS ENUM ('c1', 'c2');
CREATE TABLE s.tc (x s.color);
INSERT INTO s.tc VALUES ('c2'), ('c1');
SELECT x, pg_typeof(x) FROM s.tc ORDER BY x;
SELECT 'c1'::s.color, format_type('s.color'::regtype, NULL);
SELECT 'c1'::color;
-- DROP
DROP TYPE rainbow;
DROP TYPE planet, empty_e;
DROP TYPE IF EXISTS planet;
DROP TYPE nosuch;
DROP TABLE ta;
DROP TABLE t;
DROP TYPE rainbow;
SELECT count(*) FROM pg_enum e JOIN pg_type t ON t.oid = e.enumtypid WHERE t.typname = 'rainbow';
