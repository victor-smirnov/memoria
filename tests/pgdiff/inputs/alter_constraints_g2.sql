-- G2 (docs/sql-pg-gaps-design.md): ALTER TABLE ADD / DROP / VALIDATE CONSTRAINT
-- of a table's own keys and checks.
CREATE TABLE t (a int, b text, c int);
INSERT INTO t VALUES (1, 'x', 10), (2, 'y', 20), (3, NULL, NULL);

-- CHECK
ALTER TABLE t ADD CHECK (c > 0);
ALTER TABLE t ADD CONSTRAINT c_small CHECK (c < 15);
ALTER TABLE t ADD CONSTRAINT c_small CHECK (c < 25);
INSERT INTO t VALUES (4, 'z', 30);
INSERT INTO t VALUES (4, 'z', -1);
ALTER TABLE t ADD CHECK (a > 0 AND c > 0);
ALTER TABLE t ADD CONSTRAINT nv CHECK (c > 15) NOT VALID;
INSERT INTO t VALUES (5, 'w', 12);
ALTER TABLE t VALIDATE CONSTRAINT nv;
DELETE FROM t WHERE c = 10;
ALTER TABLE t VALIDATE CONSTRAINT nv;
ALTER TABLE t ADD UNIQUE (a) NOT VALID;
SELECT conname, contype, convalidated, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 't'::regclass ORDER BY conname;
ALTER TABLE t DROP CONSTRAINT c_small;
ALTER TABLE t DROP CONSTRAINT t_c_check;
ALTER TABLE t DROP CONSTRAINT t_check;
ALTER TABLE t DROP CONSTRAINT nv;
INSERT INTO t VALUES (6, 'v', -5);
DELETE FROM t WHERE a = 6;

-- PRIMARY KEY, UNIQUE
ALTER TABLE t ADD PRIMARY KEY (b);
UPDATE t SET b = 'q' WHERE b IS NULL;
ALTER TABLE t ADD UNIQUE (c);
INSERT INTO t VALUES (7, 'y', 7);
ALTER TABLE t ADD UNIQUE (b);
DELETE FROM t WHERE a = 7;
ALTER TABLE t ADD PRIMARY KEY (a);
ALTER TABLE t ADD PRIMARY KEY (b);
ALTER TABLE t ADD CONSTRAINT bu UNIQUE (b, c);
ALTER TABLE t ADD UNIQUE (b);
SELECT conname, contype, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 't'::regclass ORDER BY conname;
SELECT indexrelid::regclass, indisunique, indisprimary FROM pg_index WHERE indrelid = 't'::regclass ORDER BY 1;
SELECT attname, attnotnull FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 ORDER BY attnum;
INSERT INTO t VALUES (1, 'n', 1);
INSERT INTO t VALUES (NULL, 'n', 1);
INSERT INTO t VALUES (9, 'x', 9);
INSERT INTO t VALUES (9, 'n', 9);
SELECT * FROM t ORDER BY a;
SELECT * FROM t WHERE a = 2;
CREATE INDEX t_pkey2 ON t (c);
ALTER TABLE t ADD CONSTRAINT t_pkey2 UNIQUE (c);
-- a primary key of an integer column, rows in no order
CREATE TABLE k (id int, v text);
INSERT INTO k VALUES (5, 'e'), (1, 'a'), (3, 'c');
ALTER TABLE k ADD PRIMARY KEY (id);
SELECT * FROM k;
SELECT * FROM k WHERE id = 3;
INSERT INTO k VALUES (3, 'x');
INSERT INTO k VALUES (2, 'b');
SELECT * FROM k WHERE id BETWEEN 2 AND 4;
-- duplicates, NULLs
CREATE TABLE d (a int, b int);
INSERT INTO d VALUES (1, 1), (1, 1), (NULL, 2), (NULL, 2);
ALTER TABLE d ADD UNIQUE (a);
ALTER TABLE d ADD UNIQUE (a, b);
ALTER TABLE d ADD UNIQUE (b);
ALTER TABLE d ADD PRIMARY KEY (b);
DELETE FROM d WHERE a IS NULL;
ALTER TABLE d ADD PRIMARY KEY (a);
ALTER TABLE d ADD CONSTRAINT dk UNIQUE (nosuch);

-- DROP CONSTRAINT of a key
ALTER TABLE t DROP CONSTRAINT bu;
INSERT INTO t VALUES (10, 'x10', 2);
ALTER TABLE t DROP CONSTRAINT t_pkey;
INSERT INTO t VALUES (1, 'n', 1);
SELECT attname, attnotnull FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 ORDER BY attnum;
CREATE TABLE p (id int PRIMARY KEY);
CREATE TABLE ch (pid int REFERENCES p);
ALTER TABLE p DROP CONSTRAINT p_pkey;
ALTER TABLE p DROP CONSTRAINT p_pkey CASCADE;
INSERT INTO ch VALUES (42);
ALTER TABLE p DROP CONSTRAINT IF EXISTS p_pkey;
ALTER TABLE p DROP CONSTRAINT p_pkey;
-- several actions, one failing
BEGIN;
ALTER TABLE d ADD UNIQUE (b), ADD CHECK (b > 100);
ROLLBACK;
SELECT conname FROM pg_constraint WHERE conrelid = 'd'::regclass ORDER BY 1;
