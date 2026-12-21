-- G4 (docs/sql-pg-gaps-design.md): generated columns.
CREATE TABLE t (a int, b int, s int GENERATED ALWAYS AS (a + b) STORED, v text GENERATED ALWAYS AS ('x'::text || a::text) STORED);
INSERT INTO t (a, b) VALUES (1, 2), (3, NULL);
INSERT INTO t VALUES (5, 6, DEFAULT, DEFAULT);
INSERT INTO t VALUES (5, 6, 11);
INSERT INTO t (a, s) SELECT 1, 2;
SELECT * FROM t ORDER BY a, b;
UPDATE t SET b = 10 WHERE a = 3 RETURNING *;
UPDATE t SET s = 1;
UPDATE t SET s = DEFAULT WHERE a = 1 RETURNING *;
INSERT INTO t (a, b) VALUES (2, 2) RETURNING s, v;
-- definitions refused
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (random()::int) STORED);
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (a) STORED, h int GENERATED ALWAYS AS (g) STORED);
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS ((SELECT 1)) STORED);
CREATE TABLE bad (a int, g int DEFAULT 1 GENERATED ALWAYS AS (a) STORED);
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (a) STORED DEFAULT 1);
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (a) STORED GENERATED ALWAYS AS (a) STORED);
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (count(a)) STORED);
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (nosuch) STORED);
CREATE TABLE bad (a timestamptz, g text GENERATED ALWAYS AS (a::text) STORED);
-- with checks, keys, NOT NULL
CREATE TABLE k (a int, g int GENERATED ALWAYS AS (a * 2) STORED CHECK (g < 10), h int GENERATED ALWAYS AS (a - 1) STORED NOT NULL UNIQUE);
INSERT INTO k (a) VALUES (1), (2);
INSERT INTO k (a) VALUES (5);
INSERT INTO k (a) VALUES (NULL);
INSERT INTO k (a) VALUES (2);
INSERT INTO k (a) VALUES (3) ON CONFLICT (h) DO NOTHING;
INSERT INTO k (a) VALUES (3) ON CONFLICT (h) DO UPDATE SET a = 4;
SELECT * FROM k ORDER BY a;
-- ALTER
ALTER TABLE t ADD d int GENERATED ALWAYS AS (a * 2) STORED;
SELECT a, d FROM t ORDER BY a, b;
ALTER TABLE t ALTER a TYPE bigint;
ALTER TABLE t ALTER s SET EXPRESSION AS (a * b);
SELECT a, b, s FROM t ORDER BY a, b;
ALTER TABLE t ALTER s SET DEFAULT 1;
ALTER TABLE t ALTER s DROP DEFAULT;
ALTER TABLE t ALTER b SET EXPRESSION AS (1);
ALTER TABLE t RENAME a TO aa;
INSERT INTO t (aa, b) VALUES (7, 7);
SELECT aa, b, s, v, d FROM t ORDER BY aa, b;
ALTER TABLE t DROP COLUMN b;
ALTER TABLE t DROP COLUMN b CASCADE;
SELECT * FROM t ORDER BY aa;
ALTER TABLE t ALTER d DROP EXPRESSION;
INSERT INTO t (aa, d) VALUES (8, 99);
SELECT aa, d FROM t ORDER BY aa;
ALTER TABLE t ALTER d DROP EXPRESSION IF EXISTS;
ALTER TABLE t ALTER d DROP EXPRESSION;
-- catalog
SELECT attname, attgenerated, atthasdef FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 ORDER BY attnum;
SELECT a.attname, pg_get_expr(d.adbin, d.adrelid) FROM pg_attrdef d JOIN pg_attribute a ON a.attrelid = d.adrelid AND a.attnum = d.adnum
  WHERE d.adrelid = 't'::regclass ORDER BY 1;
SELECT column_name, is_generated, generation_expression, column_default FROM information_schema.columns WHERE table_name = 't' ORDER BY ordinal_position;
-- COPY
CREATE TABLE c (a int, g int GENERATED ALWAYS AS (a * 2) STORED);
COPY c FROM STDIN;
1
2
\.
SELECT * FROM c ORDER BY a;
COPY c (a, g) TO STDOUT;
COPY c (a, g) FROM STDIN;
COPY c TO STDOUT;
DROP TABLE t, k, c;
