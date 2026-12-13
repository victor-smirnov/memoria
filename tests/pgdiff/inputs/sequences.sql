-- docs/sql-sequences-design.md, SQ1: sequences against PostgreSQL's. log_cnt is
-- not compared (the engine logs no values ahead).
CREATE SEQUENCE s;
SELECT nextval('s'), nextval('s'), currval('s'), lastval();
SELECT last_value, is_called FROM s;
SELECT nextval('public.s'), nextval('"s"');
SELECT nextval('s'::regclass), currval('s'::regclass::oid);
-- descending, cycling
CREATE SEQUENCE d INCREMENT BY -2 MAXVALUE 10 MINVALUE 1 START 3 CYCLE;
SELECT nextval('d'), nextval('d'), nextval('d'), nextval('d'), nextval('d');
-- setval
SELECT setval('s', 100), nextval('s');
SELECT setval('s', 200, false), nextval('s');
SELECT setval('s', 300, true), currval('s'), lastval();
SELECT setval('s', 0);
SELECT setval('s', NULL);
SELECT nextval(NULL::regclass);
-- bounds
CREATE SEQUENCE t AS smallint MAXVALUE 3;
SELECT nextval('t'), nextval('t'), nextval('t');
SELECT nextval('t');
SELECT last_value, is_called FROM t;
ALTER SEQUENCE t RESTART;
SELECT nextval('t');
ALTER SEQUENCE t RESTART WITH 2;
SELECT nextval('t'), nextval('t');
ALTER SEQUENCE t MAXVALUE 2;
ALTER SEQUENCE t MAXVALUE 10 INCREMENT 3;
SELECT nextval('t');
ALTER SEQUENCE t AS integer;
SELECT data_type, max_value FROM pg_sequences WHERE sequencename = 't';
ALTER SEQUENCE t AS smallint MAXVALUE 100;
SELECT data_type, max_value FROM pg_sequences WHERE sequencename = 't';
ALTER SEQUENCE t AS bigint;
SELECT data_type, max_value FROM pg_sequences WHERE sequencename = 't';
CREATE SEQUENCE neg AS integer INCREMENT -1;
SELECT nextval('neg'), nextval('neg');
SELECT start_value, min_value, max_value, increment_by FROM pg_sequences WHERE sequencename = 'neg';
-- the definition's checks
CREATE SEQUENCE bad MINVALUE 5 MAXVALUE 3;
CREATE SEQUENCE bad INCREMENT 0;
CREATE SEQUENCE bad AS text;
CREATE SEQUENCE bad AS smallint MAXVALUE 100000;
CREATE SEQUENCE bad AS smallint MINVALUE -100000;
CREATE SEQUENCE bad START 0;
CREATE SEQUENCE bad START 20 MAXVALUE 10;
CREATE SEQUENCE bad CACHE 0;
CREATE SEQUENCE bad INCREMENT 1 INCREMENT 2;
CREATE SEQUENCE bad MAXVALUE 1.5;
ALTER SEQUENCE t RESTART WITH 1000;
ALTER SEQUENCE t RESTART WITH 0;
-- the session's memory
SELECT currval('d');
DISCARD SEQUENCES;
SELECT currval('s');
SELECT lastval();
CREATE SEQUENCE fresh;
SELECT currval('fresh');
-- definitions are transactional
BEGIN;
CREATE SEQUENCE gone;
SELECT nextval('gone');
ROLLBACK;
SELECT nextval('gone');
BEGIN;
ALTER SEQUENCE fresh INCREMENT 10;
ROLLBACK;
SELECT nextval('fresh');
BEGIN;
DROP SEQUENCE fresh;
ROLLBACK;
SELECT nextval('fresh');
-- names and kinds
CREATE SEQUENCE s;
CREATE SEQUENCE IF NOT EXISTS s;
CREATE TABLE tt(a int);
SELECT nextval('tt');
DROP SEQUENCE tt;
ALTER SEQUENCE tt RESTART;
DROP TABLE s;
ALTER SEQUENCE IF EXISTS nope RESTART;
ALTER SEQUENCE nope RESTART;
SELECT nextval('nope');
ALTER SEQUENCE fresh RENAME TO fresh2;
SELECT nextval('fresh2');
ALTER TABLE fresh2 RENAME TO fresh3;
SELECT nextval('fresh3');
CREATE SCHEMA sch;
CREATE SEQUENCE sch.q START 5;
SELECT nextval('sch.q');
DROP SCHEMA sch CASCADE;
CREATE TEMP SEQUENCE tmp START 7;
SELECT nextval('tmp');
BEGIN READ ONLY;
SELECT nextval('tmp');
SELECT nextval('s');
ROLLBACK;
BEGIN READ ONLY;
SELECT setval('s', 5);
ROLLBACK;
-- the catalogs
SELECT relname, relkind FROM pg_class WHERE relkind = 'S' ORDER BY 1;
SELECT c.relname, s.seqtypid::regtype, s.seqstart, s.seqincrement, s.seqmax, s.seqmin, s.seqcache, s.seqcycle
  FROM pg_sequence s JOIN pg_class c ON c.oid = s.seqrelid ORDER BY 1;
SELECT schemaname, sequencename, data_type, start_value, min_value, max_value, increment_by, cycle, cache_size, last_value
  FROM pg_sequences WHERE schemaname = 'public' ORDER BY 2;
SELECT sequence_schema, sequence_name, data_type, numeric_precision, start_value, minimum_value, maximum_value,
       increment, cycle_option FROM information_schema.sequences ORDER BY 2;
SELECT attname, atttypid::regtype, attnum FROM pg_attribute WHERE attrelid = 's'::regclass AND attnum > 0 ORDER BY attnum;
SELECT pg_sequence_last_value('s'), pg_sequence_last_value('d');
CREATE SEQUENCE unused;
SELECT pg_sequence_last_value('unused');
-- DML on a sequence
INSERT INTO s VALUES (1, 0, true);
UPDATE s SET last_value = 5;
DELETE FROM s;
TRUNCATE s;
DROP SEQUENCE s, d, t, neg, fresh3, gone, unused, tmp;
DROP SEQUENCE IF EXISTS s, nope;
DROP TABLE tt;
-- T1: ALTER SEQUENCE (RESTART too) is rolled back with its transaction, and the
-- transaction's uses of the sequence after it (PostgreSQL's new relfilenode;
-- Memoria's state is the snapshot's, so all of them).
CREATE SEQUENCE r;
SELECT nextval('r'), nextval('r');
BEGIN;
ALTER SEQUENCE r RESTART;
SELECT nextval('r');
ROLLBACK;
SELECT nextval('r');
BEGIN;
ALTER SEQUENCE r INCREMENT 10;
SELECT nextval('r'), nextval('r');
SELECT setval('r', 500);
ROLLBACK;
SELECT nextval('r');
BEGIN;
ALTER SEQUENCE r INCREMENT 10;
SELECT nextval('r');
COMMIT;
SELECT nextval('r');
BEGIN;
SAVEPOINT a;
ALTER SEQUENCE r RESTART WITH 1000;
SELECT nextval('r');
ROLLBACK TO a;
SELECT nextval('r');
SAVEPOINT b;
ALTER SEQUENCE r INCREMENT 1;
SELECT nextval('r');
RELEASE b;
SELECT nextval('r');
COMMIT;
SELECT nextval('r'), currval('r');
DROP SEQUENCE r;
-- S2: the state is the snapshot's (docs/sql-sequences-design.md): a rollback
-- gives the values back. PostgreSQL's state is not transactional: the known
-- differences (expected/sequences.sql.diffs).
CREATE SEQUENCE rb;
SELECT nextval('rb');
BEGIN;
SELECT nextval('rb'), nextval('rb');
ROLLBACK;
SELECT nextval('rb');
SELECT nextval('rb'), 1 / 0;
SELECT nextval('rb');
DROP SEQUENCE rb;
