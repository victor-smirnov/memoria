-- G10 (docs/sql-pg-gaps-design.md): indexes on expressions, partial indexes,
-- key options, WITH (storage parameters), COMMENT ON.
CREATE TABLE g10t (a int, s text, d date);
INSERT INTO g10t VALUES (1, 'Abc', '2020-01-01'), (2, 'abd', NULL), (-1, 'ABC', '2021-02-03');
CREATE INDEX g10_e ON g10t (lower(s) DESC NULLS LAST, (a + 1)) WITH (fillfactor = 50) WHERE a > 0;
CREATE INDEX ON g10t (a DESC);
CREATE INDEX ON g10t (a NULLS FIRST);
CREATE INDEX ON g10t ((a * 2));
CREATE INDEX ON g10t (upper(s));
CREATE INDEX g10_p ON g10t (d) WHERE d IS NOT NULL;
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'g10t' ORDER BY 1;
SELECT c.relname, i.indkey, i.indoption, i.indexprs IS NOT NULL AS has_exprs, i.indpred IS NOT NULL AS has_pred
  FROM pg_index i JOIN pg_class c ON c.oid = i.indexrelid WHERE i.indrelid = 'g10t'::regclass ORDER BY 1;
SELECT pg_get_indexdef('g10_e'::regclass, 1, true), pg_get_indexdef('g10_e'::regclass, 2, true);
-- a partial unique index
CREATE UNIQUE INDEX g10_u ON g10t (lower(s)) WHERE a > 0;
INSERT INTO g10t VALUES (3, 'ABD', NULL);
INSERT INTO g10t VALUES (-3, 'ABD', NULL);
UPDATE g10t SET a = 5 WHERE a = -3;
UPDATE g10t SET s = 'zzz' WHERE a = 2;
INSERT INTO g10t VALUES (6, 'abd', NULL);
CREATE UNIQUE INDEX g10_u2 ON g10t (lower(s));
SELECT a, s FROM g10t ORDER BY a;
-- a column renamed, its type changed, dropped
ALTER TABLE g10t RENAME COLUMN s TO str;
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'g10t' ORDER BY 1;
ALTER TABLE g10t ALTER COLUMN a TYPE bigint;
INSERT INTO g10t VALUES (7, 'ABD', NULL);
ALTER TABLE g10t DROP COLUMN d;
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'g10t' ORDER BY 1;
-- refused definitions
CREATE INDEX ON g10t (now());
CREATE INDEX ON g10t ((random() > 0.5));
CREATE INDEX ON g10t (a) WHERE now() > '2020-01-01';
CREATE INDEX ON g10t ((a + (SELECT 1)));
CREATE INDEX ON g10t (a) WHERE a > (SELECT 1);
CREATE INDEX ON g10t ((count(a)));
CREATE INDEX ON g10t ((nope + 1));
CREATE INDEX ON g10t (a) WHERE a;
-- storage parameters
CREATE INDEX ON g10t (a) WITH (foo = 1);
CREATE INDEX ON g10t (a) WITH (fillfactor = 5);
CREATE INDEX ON g10t (a) WITH (fillfactor = 'x');
CREATE INDEX ON g10t (a) WITH (deduplicate_items = maybe);
CREATE INDEX g10_w ON g10t (a) WITH (deduplicate_items = off, fillfactor = 90);
CREATE INDEX ON g10t (a) WITH (fillfactor = 70, fillfactor = 80);
SELECT indexdef FROM pg_indexes WHERE indexname = 'g10_w';
CREATE TABLE g10w (a int) WITH (fillfactor = 70, autovacuum_enabled = false);
CREATE TABLE g10w2 (a int) WITH (nope = 1);
CREATE TABLE g10w3 (a int) WITH (toast.autovacuum_enabled = true);
-- comments
CREATE TABLE g10c (a int PRIMARY KEY, b text, CONSTRAINT g10c_ck CHECK (a > 0));
CREATE VIEW g10v AS SELECT a FROM g10c;
CREATE INDEX g10c_b ON g10c (b);
CREATE SEQUENCE g10s;
CREATE FUNCTION g10f(int) RETURNS int LANGUAGE sql AS 'SELECT $1';
CREATE TYPE g10e AS ENUM ('x');
CREATE DOMAIN g10d AS int;
COMMENT ON TABLE g10c IS 'a table';
COMMENT ON COLUMN g10c.b IS 'a column';
COMMENT ON COLUMN public.g10c.a IS 'the key';
COMMENT ON VIEW g10v IS 'a view';
COMMENT ON COLUMN g10v.a IS 'a view''s column';
COMMENT ON INDEX g10c_b IS 'an index';
COMMENT ON SEQUENCE g10s IS 'a sequence';
COMMENT ON FUNCTION g10f(int) IS 'a function';
COMMENT ON TYPE g10e IS 'an enum';
COMMENT ON DOMAIN g10d IS 'a domain';
COMMENT ON CONSTRAINT g10c_ck ON g10c IS 'a check';
COMMENT ON CONSTRAINT g10c_pkey ON g10c IS 'a key';
SELECT obj_description('g10c'::regclass, 'pg_class'), obj_description('g10c'::regclass), col_description('g10c'::regclass, 2),
       col_description('g10v'::regclass, 1), obj_description('g10f'::regproc, 'pg_proc'), obj_description('g10e'::regtype, 'pg_type');
SELECT c.relname, d.objsubid, d.description FROM pg_description d JOIN pg_class c ON c.oid = d.objoid
  WHERE d.classoid = 'pg_class'::regclass AND c.relname LIKE 'g10%' ORDER BY 1, 2;
SELECT conname, description FROM pg_description d JOIN pg_constraint c ON c.oid = d.objoid WHERE conname LIKE 'g10c%' ORDER BY 1;
COMMENT ON TABLE g10v IS 'x';
COMMENT ON VIEW g10c IS 'x';
COMMENT ON COLUMN g10c.zz IS 'x';
COMMENT ON TABLE g10nope IS 'x';
COMMENT ON FUNCTION g10f(text) IS 'x';
COMMENT ON CONSTRAINT nope ON g10c IS 'x';
COMMENT ON TABLE g10c IS NULL;
COMMENT ON COLUMN g10c.b IS '';
SELECT obj_description('g10c'::regclass, 'pg_class'), col_description('g10c'::regclass, 2), col_description('g10c'::regclass, 1);
DROP TABLE g10c CASCADE;
SELECT count(*) FROM pg_description d JOIN pg_class c ON c.oid = d.objoid WHERE c.relname LIKE 'g10c%';
