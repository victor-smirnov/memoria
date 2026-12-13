-- docs/sql-sequences-design.md, SQ2: serial, OWNED BY, the defaults' dependencies,
-- TRUNCATE ... RESTART IDENTITY, pg_get_serial_sequence.
CREATE TABLE t(id serial PRIMARY KEY, v text);
INSERT INTO t(v) VALUES ('a'), ('b') RETURNING id;
INSERT INTO t VALUES (DEFAULT, 'c') RETURNING *;
INSERT INTO t(v) VALUES ('d') RETURNING id;
INSERT INTO t VALUES (10, 'given');
SELECT currval('t_id_seq'), pg_get_serial_sequence('t', 'id'), pg_get_serial_sequence('public.t', 'v');
SELECT column_name, column_default, is_nullable, data_type FROM information_schema.columns
  WHERE table_name = 't' ORDER BY ordinal_position;
SELECT sequencename, data_type, max_value FROM pg_sequences ORDER BY 1;
INSERT INTO t VALUES (NULL, 'null id');
-- the three sizes, a clash of names
CREATE TABLE s(a smallserial, b bigserial, c serial2, d serial8, e serial4);
SELECT sequencename, data_type FROM pg_sequences WHERE sequencename LIKE 's\_%' ORDER BY 1;
CREATE SEQUENCE u_x_seq;
CREATE TABLE u(x serial);
SELECT pg_get_serial_sequence('u', 'x');
CREATE TABLE w(x serial DEFAULT 5);
-- a column added
ALTER TABLE t ADD COLUMN n bigserial;
SELECT id, n FROM t ORDER BY id;
SELECT pg_get_serial_sequence('t', 'n');
-- dependencies: a default holds its sequence; the table owns it
DROP SEQUENCE t_id_seq;
DROP SEQUENCE t_n_seq CASCADE;
SELECT column_name, column_default FROM information_schema.columns WHERE table_name = 't' ORDER BY ordinal_position;
CREATE SEQUENCE free;
CREATE TABLE f(x int DEFAULT nextval('free'), y int);
INSERT INTO f(y) VALUES (1) RETURNING x;
DROP SEQUENCE free;
ALTER SEQUENCE free RENAME TO free2;
INSERT INTO f(y) VALUES (2) RETURNING x;
SELECT column_default FROM information_schema.columns WHERE table_name = 'f' AND column_name = 'x';
ALTER TABLE f ALTER COLUMN x DROP DEFAULT;
DROP SEQUENCE free2;
ALTER TABLE f ALTER COLUMN x SET DEFAULT 42;
INSERT INTO f(y) VALUES (3) RETURNING x;
ALTER TABLE f ALTER COLUMN nope SET DEFAULT 1;
-- OWNED BY
CREATE SEQUENCE o OWNED BY f.y;
SELECT pg_get_serial_sequence('f', 'y');
ALTER SEQUENCE o OWNED BY NONE;
SELECT pg_get_serial_sequence('f', 'y');
ALTER SEQUENCE o OWNED BY f.nope;
ALTER SEQUENCE o OWNED BY nope.y;
ALTER SEQUENCE o OWNED BY y;
ALTER SEQUENCE o OWNED BY f.y;
ALTER TABLE f DROP COLUMN y;
SELECT count(*) FROM pg_class WHERE relname = 'o';
CREATE SEQUENCE o2 OWNED BY f.x;
DROP TABLE f;
SELECT count(*) FROM pg_class WHERE relname IN ('o2', 'f');
-- TRUNCATE ... RESTART IDENTITY, transactional
CREATE TABLE r(id serial, v int);
INSERT INTO r(v) VALUES (1), (2), (3);
TRUNCATE r CONTINUE IDENTITY;
INSERT INTO r(v) VALUES (4) RETURNING id;
BEGIN;
TRUNCATE r RESTART IDENTITY;
INSERT INTO r(v) VALUES (5) RETURNING id;
ROLLBACK;
INSERT INTO r(v) VALUES (6) RETURNING id;
TRUNCATE TABLE r RESTART IDENTITY;
INSERT INTO r(v) VALUES (7) RETURNING id;
-- a renamed table and column keep their sequence
ALTER TABLE r RENAME TO r2;
ALTER TABLE r2 RENAME COLUMN id TO ident;
INSERT INTO r2(v) VALUES (8) RETURNING ident;
SELECT pg_get_serial_sequence('r2', 'ident');
ALTER SEQUENCE r_id_seq RENAME TO r2_seq;
INSERT INTO r2(v) VALUES (9) RETURNING ident;
SELECT column_default FROM information_schema.columns WHERE table_name = 'r2' AND column_name = 'ident';
-- a schema's table
CREATE SCHEMA sc;
CREATE TABLE sc.t(id bigserial, v int);
INSERT INTO sc.t(v) VALUES (1) RETURNING id;
SELECT pg_get_serial_sequence('sc.t', 'id');
SELECT column_default FROM information_schema.columns WHERE table_schema = 'sc' AND column_name = 'id';
DROP SCHEMA sc CASCADE;
-- a table's sequence another table's default uses
CREATE TABLE own(id serial);
CREATE TABLE uses(k int DEFAULT nextval('own_id_seq'));
DROP TABLE own;
DROP TABLE own CASCADE;
SELECT column_default FROM information_schema.columns WHERE table_name = 'uses';
DROP TABLE uses;
DROP TABLE t, s, u, r2;
SELECT count(*) FROM pg_sequences;
DROP SEQUENCE u_x_seq, o;
-- psql's \d: the default, "Owned by" (pg_depend)
CREATE TABLE d(id serial PRIMARY KEY, v text);
CREATE SEQUENCE plain START 5 INCREMENT 2;
\d d
\d d_id_seq
\d plain
\ds
DROP TABLE d;
DROP SEQUENCE plain;
-- S-R12 (PostgreSQL's regression sequence.sql): a default of nextval('name'::text)
-- is looked up at each call (no dependency); OWNED BY an index; START TRANSACTION's
-- tag. (OWNED BY a view: PostgreSQL's, refused here: an owner is a table.)
CREATE SEQUENCE late;
CREATE TABLE lt(a int DEFAULT nextval('late'::text), b int DEFAULT nextval('late'::regclass));
DROP SEQUENCE late;
DROP TABLE lt;
DROP SEQUENCE late;
CREATE TABLE ob(a int PRIMARY KEY);
CREATE INDEX ob_i ON ob(a);
CREATE VIEW ob_v AS SELECT a FROM ob;
CREATE SEQUENCE x OWNED BY ob_i.a;
DROP VIEW ob_v;
DROP TABLE ob;
START TRANSACTION READ ONLY;
COMMIT;
start transaction;
ROLLBACK;
