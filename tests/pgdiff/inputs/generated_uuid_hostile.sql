-- Series 13 H-R4 (docs/pg-gaps-cluster-review.md): generated columns (G4), uuid and an
-- error's fields (G5), hostile.
-- Generated columns and triggers: BEFORE sees the base columns, AFTER the computed ones.
CREATE TABLE g (id int PRIMARY KEY, a int, b int, s int GENERATED ALWAYS AS (a * 10 + b) STORED,
                t text GENERATED ALWAYS AS (coalesce(a::text, 'n') || '/' || coalesce(b::text, 'n')) STORED);
CREATE FUNCTION g_before() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  RAISE NOTICE 'before % new.s=% new.t=%', TG_OP, NEW.s, NEW.t;
  NEW.b := coalesce(NEW.b, 0) + 1;
  RETURN NEW;
END $$;
CREATE FUNCTION g_after() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  RAISE NOTICE 'after % new.s=% new.t=%', TG_OP, NEW.s, NEW.t;
  RETURN NULL;
END $$;
CREATE TRIGGER g_b BEFORE INSERT OR UPDATE ON g FOR EACH ROW EXECUTE FUNCTION g_before();
CREATE TRIGGER g_a AFTER INSERT OR UPDATE ON g FOR EACH ROW EXECUTE FUNCTION g_after();
INSERT INTO g (id, a, b) VALUES (1, 1, 1);
INSERT INTO g (id, a) VALUES (2, 2) RETURNING *;
UPDATE g SET a = a + 1 WHERE id = 1 RETURNING s, t;
SELECT * FROM g ORDER BY id;
-- A BEFORE trigger's write to the generated column.
CREATE FUNCTION g_poke() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  NEW.s := 999;
  RETURN NEW;
END $$;
CREATE TRIGGER g_c BEFORE INSERT ON g FOR EACH ROW EXECUTE FUNCTION g_poke();
INSERT INTO g (id, a, b) VALUES (3, 3, 3);
SELECT * FROM g ORDER BY id;
DROP TRIGGER g_c ON g;
DROP TRIGGER g_b ON g;
DROP TRIGGER g_a ON g;
-- Values given for it: VALUES, SELECT *, ON CONFLICT, MERGE, multi-row DEFAULT.
INSERT INTO g VALUES (4, 1, 2, DEFAULT, DEFAULT), (5, 1, 3, DEFAULT, DEFAULT);
INSERT INTO g VALUES (6, 1, 2, DEFAULT, 'x');
INSERT INTO g SELECT * FROM g WHERE id = 4;
INSERT INTO g (id, a, b, s) SELECT 7, 1, 1, NULL;
INSERT INTO g (id, a, b) VALUES (4, 9, 9) ON CONFLICT (id) DO UPDATE SET s = 1;
INSERT INTO g (id, a, b) VALUES (4, 9, 9) ON CONFLICT (id) DO UPDATE SET b = excluded.s RETURNING *;
UPDATE g SET (a, s) = (1, 2) WHERE id = 4;
UPDATE g SET (a, b) = (s, t::int) WHERE false;
MERGE INTO g USING (VALUES (5, 7)) v(id, x) ON g.id = v.id WHEN MATCHED THEN UPDATE SET a = v.x RETURNING g.*;
MERGE INTO g USING (VALUES (8, 7)) v(id, x) ON g.id = v.id WHEN NOT MATCHED THEN INSERT (id, a, s) VALUES (v.id, v.x, 1);
MERGE INTO g USING (VALUES (8, 7)) v(id, x) ON g.id = v.id WHEN NOT MATCHED THEN INSERT VALUES (v.id, v.x, 1, DEFAULT, DEFAULT) RETURNING *;
SELECT * FROM g ORDER BY id;
-- Errors raised by the expression, at INSERT and at ALTER.
CREATE TABLE gd (a int, b int, q int GENERATED ALWAYS AS (a / b) STORED);
INSERT INTO gd VALUES (1, 0);
INSERT INTO gd VALUES (1, 1), (2, 1);
UPDATE gd SET b = 0 WHERE a = 2;
ALTER TABLE gd ADD r int GENERATED ALWAYS AS (100 / (a - 1)) STORED;
ALTER TABLE gd ALTER q SET EXPRESSION AS (a / (b - 1));
SELECT * FROM gd ORDER BY a;
-- Over a domain and to a domain; keys, a foreign key on one, an index on one.
CREATE DOMAIN small AS int CHECK (VALUE < 100);
CREATE TABLE gk (a small, g small GENERATED ALWAYS AS (a * 2) STORED UNIQUE);
INSERT INTO gk VALUES (10), (40);
INSERT INTO gk VALUES (60);
INSERT INTO gk VALUES (20);
CREATE TABLE gr (x int PRIMARY KEY);
INSERT INTO gr VALUES (2), (4);
CREATE TABLE gf (a int, g int GENERATED ALWAYS AS (a * 2) STORED REFERENCES gr);
INSERT INTO gf VALUES (1), (2);
INSERT INTO gf VALUES (3);
CREATE TABLE gf2 (a int, g int GENERATED ALWAYS AS (a * 2) STORED REFERENCES gr ON UPDATE CASCADE);
CREATE TABLE gf3 (a int, g int GENERATED ALWAYS AS (a * 2) STORED REFERENCES gr ON DELETE SET NULL);
CREATE TABLE gf4 (a int, g int GENERATED ALWAYS AS (a * 2) STORED REFERENCES gr ON DELETE CASCADE);
CREATE INDEX gk_i ON gk ((g + 1));
SELECT a, g FROM gk WHERE g + 1 = 21;
-- Definitions refused or taken.
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (ctid::text::int) STORED);
DROP TABLE IF EXISTS bad;
CREATE TABLE gt (a int, g oid GENERATED ALWAYS AS (tableoid) STORED);
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (a) STORED PRIMARY KEY, h int GENERATED ALWAYS AS (a) VIRTUAL PRIMARY KEY);
DROP TABLE IF EXISTS bad;
CREATE TABLE bad (g int GENERATED ALWAYS AS (1) STORED, PRIMARY KEY (g));
DROP TABLE IF EXISTS bad;
CREATE TABLE gc (g int GENERATED ALWAYS AS (1) STORED);
INSERT INTO gc DEFAULT VALUES;
SELECT * FROM gc;
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (a + nextval('x')) STORED);
DROP TABLE IF EXISTS bad;
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (generate_series(1, a)) STORED);
DROP TABLE IF EXISTS bad;
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (row_number() OVER ()) STORED);
DROP TABLE IF EXISTS bad;
CREATE TABLE bad (a int, g int GENERATED ALWAYS AS (a) STORED, CHECK (g > 0), GENERATED ALWAYS AS (a));
DROP TABLE IF EXISTS bad;
CREATE TABLE bad (a int GENERATED ALWAYS AS IDENTITY, g int GENERATED ALWAYS AS (a) STORED);
DROP TABLE IF EXISTS bad;
CREATE TABLE gi (a int GENERATED ALWAYS AS IDENTITY, b int, g int GENERATED ALWAYS AS (b * 2) STORED);
INSERT INTO gi (b) VALUES (1), (2) RETURNING *;
CREATE TABLE bad (a text, g text GENERATED ALWAYS AS (a COLLATE "C") STORED);
DROP TABLE IF EXISTS bad;
CREATE TABLE gcoll (a text, g text COLLATE "C" GENERATED ALWAYS AS (upper(a)) STORED);
INSERT INTO gcoll VALUES ('b'), ('B'), ('a');
SELECT g FROM gcoll ORDER BY g;
-- VIRTUAL ones.
CREATE TABLE gv (a int, v int GENERATED ALWAYS AS (a * 3), w int GENERATED ALWAYS AS (a + 1) VIRTUAL);
INSERT INTO gv VALUES (1), (2);
INSERT INTO gv VALUES (3, 9);
SELECT * FROM gv ORDER BY a;
UPDATE gv SET a = 5 WHERE a = 1 RETURNING v, w;
ALTER TABLE gv ALTER v DROP EXPRESSION;
CREATE FUNCTION g_twice(int) RETURNS int LANGUAGE sql IMMUTABLE AS 'SELECT $1 * 2';
CREATE TABLE bad (a int, v int GENERATED ALWAYS AS (g_twice(a)) VIRTUAL);
DROP TABLE IF EXISTS bad;
CREATE TABLE gu (a int, v int GENERATED ALWAYS AS (g_twice(a)) STORED);
INSERT INTO gu VALUES (4);
SELECT * FROM gu;
CREATE TABLE bad (a int, v small GENERATED ALWAYS AS (a) VIRTUAL);
DROP TABLE IF EXISTS bad;
SELECT attname, attgenerated FROM pg_attribute WHERE attrelid = 'gv'::regclass AND attnum > 0 ORDER BY attnum;
CREATE INDEX ON gv (v);
CREATE UNIQUE INDEX ON gv (w);
ALTER TABLE gv ADD PRIMARY KEY (v);
ALTER TABLE gv ADD UNIQUE (w);
CREATE TABLE bad (a int, v int GENERATED ALWAYS AS (a) VIRTUAL REFERENCES gr);
DROP TABLE IF EXISTS bad;
CREATE TYPE gmood AS ENUM ('a', 'b');
CREATE TABLE bad (a int, v gmood GENERATED ALWAYS AS ('a') VIRTUAL);
DROP TABLE IF EXISTS bad;
CREATE TABLE bad (a int, v int GENERATED ALWAYS AS (a) VIRTUAL, UNIQUE (v));
DROP TABLE IF EXISTS bad;
-- ALTER over generated columns.
ALTER TABLE g ALTER s TYPE bigint;
SELECT pg_typeof(s), s FROM g WHERE id = 4;
ALTER TABLE g ALTER a TYPE bigint;
ALTER TABLE g ALTER s SET EXPRESSION AS (s + 1);
ALTER TABLE g ALTER s SET EXPRESSION AS (t::int);
ALTER TABLE g ALTER a SET EXPRESSION AS (1);
ALTER TABLE g ALTER s ADD GENERATED ALWAYS AS IDENTITY;
ALTER TABLE g ALTER s SET NOT NULL;
ALTER TABLE g ADD CONSTRAINT s_pos CHECK (s > 1000);
ALTER TABLE g ADD CONSTRAINT s_pos CHECK (s > 0);
ALTER TABLE g RENAME b TO bb;
SELECT pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid = 'g'::regclass ORDER BY adnum;
ALTER TABLE g DROP COLUMN a;
ALTER TABLE g DROP COLUMN a CASCADE;
SELECT * FROM g ORDER BY id;
\d g
CREATE TABLE glike (LIKE gd INCLUDING GENERATED);
INSERT INTO glike (a, b) VALUES (6, 3);
SELECT * FROM glike;
CREATE TABLE glike3 (LIKE gk INCLUDING ALL);
\d glike3
INSERT INTO glike3 (a) VALUES (70);
CREATE TABLE glike2 (LIKE gd);
INSERT INTO glike2 VALUES (6, 3, 7);
SELECT * FROM glike2;
-- COPY: a list without them, the rows' values computed; a BEFORE trigger's change seen.
CREATE TABLE gcopy (a int, g int GENERATED ALWAYS AS (a + 100) STORED, b text);
COPY gcopy (a, b) FROM STDIN;
1	x
\N	y
\.
COPY gcopy FROM STDIN;
2	z
\.
COPY gcopy FROM STDIN (FORMAT csv);
3,w
\.
SELECT * FROM gcopy ORDER BY a NULLS FIRST;
COPY gcopy TO STDOUT;
COPY (SELECT g FROM gcopy ORDER BY a) TO STDOUT;
-- uuid: input forms.
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid, '{a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11}'::uuid, 'A0EEBC999C0B4EF8BB6D6BB9BD380A11'::uuid;
SELECT 'a0eebc99-9c0b4ef8-bb6d6bb9-bd380a11'::uuid, 'a0ee-bc99-9c0b-4ef8-bb6d-6bb9-bd38-0a11'::uuid;
SELECT 'a0eebc999c0b4ef8bb6d6bb9bd380a1'::uuid;
SELECT 'a0eebc999c0b4ef8bb6d6bb9bd380a111'::uuid;
SELECT '{a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid;
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11}'::uuid;
SELECT ' a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid;
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11 '::uuid;
SELECT 'a0eebc99--9c0b-4ef8-bb6d-6bb9bd380a11'::uuid;
SELECT '-a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid;
SELECT 'g0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid;
SELECT ''::uuid;
SELECT '{}'::uuid;
SELECT NULL::uuid, NULL::uuid IS NULL;
-- Order, keys, joins, groups.
CREATE TABLE uu (u uuid PRIMARY KEY, n int);
INSERT INTO uu VALUES ('00000000-0000-0000-0000-000000000000', 1), ('ffffffff-ffff-ffff-ffff-ffffffffffff', 2),
  ('7fffffff-ffff-ffff-ffff-ffffffffffff', 3), ('80000000-0000-0000-0000-000000000000', 4), ('00000000-0000-0000-0000-000000000001', 5);
INSERT INTO uu VALUES ('{00000000-0000-0000-0000-000000000001}', 6);
SELECT u, n FROM uu ORDER BY u;
SELECT u FROM uu ORDER BY u DESC LIMIT 2;
SELECT count(*) FROM uu a JOIN uu b ON a.u = b.u;
SELECT u < '80000000-0000-0000-0000-000000000000', u > '7fffffff-ffff-ffff-ffff-ffffffffffff' FROM uu ORDER BY n;
SELECT count(DISTINCT u), count(*) FROM (SELECT u FROM uu UNION ALL SELECT u FROM uu) s;
SELECT u FROM uu WHERE u IN ('00000000-0000-0000-0000-000000000001', 'ffffffff-ffff-ffff-ffff-ffffffffffff') ORDER BY 1;
SELECT u FROM uu WHERE u BETWEEN '00000000-0000-0000-0000-000000000001' AND '80000000-0000-0000-0000-000000000000' ORDER BY 1;
SELECT min(u) FROM uu;
SELECT max(u) FROM uu;
SELECT array_agg(u ORDER BY u)::text FROM uu WHERE n < 3;
SELECT ARRAY['a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid, NULL], '{a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11,NULL}'::uuid[];
SELECT ROW('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid, 1);
-- Casts.
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid::text, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid::varchar(10), 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid::char(5);
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid::bytea;
SELECT '\xa0eebc999c0b4ef8bb6d6bb9bd380a11'::bytea::uuid;
SELECT '\x01'::bytea::uuid;
SELECT ('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid::bytea)::uuid = 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11';
SELECT 1::uuid;
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid || 'x';
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid = 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11';
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid = 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::text;
-- Generators and extractors.
SELECT uuid_extract_version(gen_random_uuid()), uuid_extract_version(uuidv4()), uuid_extract_version(uuidv7());
SELECT uuid_extract_version('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'), uuid_extract_version('a0eebc99-9c0b-4ef8-0b6d-6bb9bd380a11');
SELECT uuid_extract_timestamp('a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'), uuid_extract_timestamp('017f22e2-79b0-7cc3-98c4-dc0c0c07398f');
SELECT uuid_extract_timestamp('c232ab00-9414-11ec-b3c8-9f6bdeced846');
SELECT uuid_extract_timestamp(uuidv7(interval '-1 day')) < now() - interval '23 hours', uuid_extract_timestamp(uuidv7()) <= clock_timestamp();
SELECT uuidv7(interval '1 day') > uuidv7(), uuidv7() < uuidv7();
SELECT gen_random_uuid() = gen_random_uuid();
SELECT count(DISTINCT gen_random_uuid()) FROM generate_series(1, 100);
SELECT uuidv7(NULL), uuid_extract_version(NULL), uuid_extract_timestamp(NULL);
CREATE TABLE bad (a int, u uuid GENERATED ALWAYS AS (gen_random_uuid()) STORED);
DROP TABLE IF EXISTS bad;
CREATE TABLE ud (id uuid PRIMARY KEY DEFAULT uuidv7(), n int);
INSERT INTO ud (n) VALUES (1), (2), (3);
SELECT count(*), count(DISTINCT id) FROM ud;
SELECT n FROM ud ORDER BY id;
-- An error's fields (GET STACKED DIAGNOSTICS): NOT NULL, CHECK, UNIQUE, foreign keys, domains, generated.
CREATE TABLE ep (id int PRIMARY KEY, v int NOT NULL CHECK (v > 0), d small);
CREATE TABLE ec (id int, p int REFERENCES ep);
INSERT INTO ep VALUES (1, 1, 1);
INSERT INTO ec VALUES (1, 1);
CREATE FUNCTION diag(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE st text; m text; s text; t text; c text; n text; d text; det text; h text;
BEGIN
  EXECUTE q;
  RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
  GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, m = MESSAGE_TEXT, s = SCHEMA_NAME, t = TABLE_NAME, c = COLUMN_NAME,
    n = CONSTRAINT_NAME, d = PG_DATATYPE_NAME, det = PG_EXCEPTION_DETAIL, h = PG_EXCEPTION_HINT;
  RETURN format('%s|%s|s=%s t=%s c=%s n=%s d=%s|%s|%s', st, m, s, t, c, n, d, det, h);
END $$;
SELECT diag('INSERT INTO ep VALUES (2, NULL, 1)');
SELECT diag('INSERT INTO ep VALUES (2, -1, 1)');
SELECT diag('INSERT INTO ep VALUES (1, 1, 1)');
SELECT diag('INSERT INTO ep VALUES (2, 1, 500)');
SELECT diag('INSERT INTO ec VALUES (2, 9)');
SELECT diag('DELETE FROM ep WHERE id = 1');
SELECT diag('UPDATE ep SET id = 5 WHERE id = 1');
SELECT diag('INSERT INTO gk VALUES (60)');
SELECT diag('INSERT INTO g (id, a, s) VALUES (50, 1, 1)');
SELECT diag('INSERT INTO gd VALUES (5, 0)');
SELECT diag('SELECT 1/0');
SELECT diag('SELECT ''x''::uuid');
SELECT diag('ALTER TABLE ep ADD CONSTRAINT big CHECK (v > 5)');
SELECT diag('ALTER TABLE ep ALTER d SET NOT NULL; UPDATE ep SET d = NULL');
SELECT diag('CREATE UNIQUE INDEX ON ec (id); INSERT INTO ec VALUES (1, 1)');
SELECT diag('SELECT nosuch(1)');
SELECT diag('SELECT abs(''x''::text)');
-- CONTEXT of nested PL/pgSQL and SQL functions.
CREATE FUNCTION inner_f(x int) RETURNS int LANGUAGE plpgsql AS $$
BEGIN
  RETURN 10 / x;
END $$;
CREATE FUNCTION outer_f(x int) RETURNS int LANGUAGE plpgsql AS $$
DECLARE r int;
BEGIN
  r := inner_f(x);
  RETURN r;
END $$;
CREATE FUNCTION sql_f(x int) RETURNS int LANGUAGE sql AS 'SELECT outer_f(x) + 1';
SELECT outer_f(0);
SELECT sql_f(0);
SELECT sql_f(a - a) FROM (VALUES (3)) v(a);
CREATE FUNCTION inl(x int) RETURNS int LANGUAGE sql AS 'SELECT 1 / x';
SELECT inl(0);
SELECT inl(a) FROM (VALUES (0)) v(a);
DO $$ BEGIN PERFORM inner_f(0); END $$;
DO $$ BEGIN RAISE EXCEPTION 'boom %', 1 USING DETAIL = 'd', HINT = 'h', ERRCODE = '22012', COLUMN = 'cc', TABLE = 'tt'; END $$;
SELECT diag('DO $d$ BEGIN RAISE EXCEPTION ''boom'' USING COLUMN = ''cc'', TABLE = ''tt'', SCHEMA = ''ss'', CONSTRAINT = ''kk'', DATATYPE = ''dd''; END $d$');
DROP TABLE g, gd, gk, gr, gf, gt, gc, gi, gcoll, gv, gu, glike, glike2, glike3, gcopy, uu, ud, ec, ep CASCADE;
DROP FUNCTION g_before(), g_after(), g_poke(), g_twice(int), diag(text), inner_f(int), outer_f(int), sql_f(int), inl(int);
DROP DOMAIN small;
DROP TYPE gmood;
