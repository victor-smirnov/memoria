-- A custom option's SET LOCAL and set_config(..., true) end with the
-- transaction (or the statement outside one) even when the option is set for
-- the first time; a test harness's trigger marks a table once a transaction so.
SELECT '[' || coalesce(current_setting('never.set', true), '<null>') || ']';
SELECT set_config('tr.m1', 'y', true);
SELECT '[' || coalesce(current_setting('tr.m1', true), '<null>') || ']';
BEGIN;
SELECT set_config('tr.m2', 'y', true);
SELECT current_setting('tr.m2', true);
COMMIT;
SELECT '[' || coalesce(current_setting('tr.m2', true), '<null>') || ']';
BEGIN;
SELECT set_config('Tr.Mixed', 'y', true);
ROLLBACK;
SELECT '[' || coalesce(current_setting('tr.mixed', true), '<null>') || ']';
BEGIN;
SET LOCAL tr.q = 'v';
SHOW tr.q;
COMMIT;
SHOW tr.q;
SELECT set_config('tr.s', 'session', false);
BEGIN;
SELECT set_config('tr.s', 'local', true);
COMMIT;
SELECT current_setting('tr.s');
BEGIN;
SET LOCAL tr.sp = 'a';
SAVEPOINT s1;
SET LOCAL tr.sp = 'b';
ROLLBACK TO s1;
SHOW tr.sp;
COMMIT;
SHOW tr.sp;
CREATE TABLE marked (tbl text);
CREATE TABLE t1 (a int);
CREATE FUNCTION mark() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  IF current_setting('tr.m' || TG_RELID::oid::text, true) = 'y' THEN RETURN NULL; END IF;
  PERFORM set_config('tr.m' || TG_RELID::oid::text, 'y', true);
  INSERT INTO marked VALUES (TG_TABLE_NAME);
  RETURN NULL;
END $$;
CREATE TRIGGER m AFTER INSERT ON t1 FOR EACH STATEMENT EXECUTE FUNCTION mark();
INSERT INTO t1 VALUES (1);
INSERT INTO t1 VALUES (2);
BEGIN;
INSERT INTO t1 VALUES (3);
INSERT INTO t1 VALUES (4);
COMMIT;
SELECT count(*) FROM marked;
DROP TABLE t1, marked;
DROP FUNCTION mark();
