-- P1d (docs/sql-fts-extensions-design.md, E3): ALTER TABLE ... ATTACH
-- PARTITION and DETACH PARTITION: the checks of the table attached (its
-- columns, NOT NULLs, CHECKs, the bound, its rows, the DEFAULT's rows), its
-- indexes and keys, what a detached partition keeps; the catalogs and psql's \d.
CREATE SCHEMA p1d;
SET search_path = p1d;
CREATE TABLE p (id int NOT NULL, a int, s text DEFAULT 'x', CONSTRAINT p_chk CHECK (id > 0), PRIMARY KEY (id, a)) PARTITION BY RANGE (a);
CREATE INDEX ON p (s);
CREATE TABLE p1 PARTITION OF p FOR VALUES FROM (0) TO (10);
INSERT INTO p VALUES (1, 1), (2, 5);
-- A table of the parent's columns attached: its rows the partition's.
CREATE TABLE n (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0));
INSERT INTO n VALUES (3, 12, 'n'), (4, 15, 'n');
CREATE INDEX n_s ON n (s);
ALTER TABLE p ATTACH PARTITION n FOR VALUES FROM (10) TO (20);
SELECT tableoid::regclass, * FROM p ORDER BY id;
SELECT * FROM p WHERE a = 12;
INSERT INTO p (id, a) VALUES (5, 18) RETURNING *;
INSERT INTO n (id, a) VALUES (6, 19) RETURNING *;
INSERT INTO p VALUES (3, 12, 'dup');
SELECT c.relname, c.relispartition, pg_get_expr(c.relpartbound, c.oid) FROM pg_class c WHERE c.relname IN ('n', 'p1') ORDER BY 1;
SELECT inhrelid::regclass, inhparent::regclass FROM pg_inherits WHERE inhparent = 'p'::regclass ORDER BY 1;
SELECT conname, contype, conislocal, coninhcount FROM pg_constraint WHERE conrelid = 'n'::regclass ORDER BY 1;
SELECT attname, attnotnull, attislocal, attinhcount, atthasdef FROM pg_attribute WHERE attrelid = 'n'::regclass AND attnum > 0 ORDER BY attnum;
SELECT indexrelid::regclass, indisunique FROM pg_index WHERE indrelid = 'n'::regclass ORDER BY 1;
\d n
-- The checks, in ATExecAttachPartition's order.
CREATE TABLE b1 (id int NOT NULL, a int NOT NULL, s text, z int, CONSTRAINT p_chk CHECK (id > 0));
ALTER TABLE p ATTACH PARTITION b1 FOR VALUES FROM (20) TO (30);
CREATE TABLE b2 (id int, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0));
ALTER TABLE p ATTACH PARTITION b2 FOR VALUES FROM (20) TO (30);
CREATE TABLE b3 (id int NOT NULL, a int NOT NULL, s text);
ALTER TABLE p ATTACH PARTITION b3 FOR VALUES FROM (20) TO (30);
CREATE TABLE b4 (id int NOT NULL, a int NOT NULL, s varchar, CONSTRAINT p_chk CHECK (id > 0));
ALTER TABLE p ATTACH PARTITION b4 FOR VALUES FROM (20) TO (30);
CREATE TABLE b5 (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 1));
ALTER TABLE p ATTACH PARTITION b5 FOR VALUES FROM (20) TO (30);
CREATE TABLE b6 (id int NOT NULL, a int NOT NULL, CONSTRAINT p_chk CHECK (id > 0));
ALTER TABLE p ATTACH PARTITION b6 FOR VALUES FROM (20) TO (30);
CREATE TABLE b7 (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0));
INSERT INTO b7 VALUES (9, 99, 'q');
ALTER TABLE p ATTACH PARTITION b7 FOR VALUES FROM (20) TO (30);
ALTER TABLE p ATTACH PARTITION b7 FOR VALUES FROM (15) TO (30);
ALTER TABLE p ATTACH PARTITION b7 FOR VALUES IN (1);
ALTER TABLE p ATTACH PARTITION n FOR VALUES FROM (40) TO (50);
ALTER TABLE n ATTACH PARTITION b7 FOR VALUES FROM (40) TO (50);
ALTER TABLE p ATTACH PARTITION p FOR VALUES FROM (40) TO (50);
ALTER TABLE p ATTACH PARTITION nope FOR VALUES FROM (40) TO (50);
ALTER TABLE nope ATTACH PARTITION b7 FOR VALUES FROM (40) TO (50);
ALTER TABLE IF EXISTS nope ATTACH PARTITION b7 FOR VALUES FROM (40) TO (50);
CREATE TABLE b8 (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0), k int GENERATED ALWAYS AS IDENTITY);
ALTER TABLE p ATTACH PARTITION b8 FOR VALUES FROM (20) TO (30);
CREATE TEMP TABLE b9 (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0));
ALTER TABLE p ATTACH PARTITION b9 FOR VALUES FROM (20) TO (30);
-- Duplicates of the parent's key in the table: its key's index not made.
CREATE TABLE b10 (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0));
INSERT INTO b10 VALUES (7, 25, 'one'), (7, 25, 'two');
ALTER TABLE p ATTACH PARTITION b10 FOR VALUES FROM (20) TO (30);
DELETE FROM b10 WHERE s = 'two';
ALTER TABLE p ATTACH PARTITION b10 FOR VALUES FROM (20) TO (30);
SELECT tableoid::regclass, * FROM p WHERE a >= 20 ORDER BY id;
INSERT INTO p VALUES (7, 25, 'dup');
-- A DEFAULT's rows the new partition would take.
CREATE TABLE pd PARTITION OF p DEFAULT;
INSERT INTO p VALUES (10, 35, 'd');
CREATE TABLE b12 (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0));
ALTER TABLE p ATTACH PARTITION b12 FOR VALUES FROM (30) TO (40);
ALTER TABLE p ATTACH PARTITION b12 FOR VALUES FROM (40) TO (50);
-- A partitioned table attached: its partitions the parent's leaves.
CREATE TABLE q (id int NOT NULL, a int NOT NULL, s text, CONSTRAINT p_chk CHECK (id > 0)) PARTITION BY LIST (id);
CREATE TABLE q1 PARTITION OF q FOR VALUES IN (11, 12);
CREATE TABLE q2 PARTITION OF q DEFAULT;
INSERT INTO q VALUES (11, 55, 'q1'), (13, 57, 'q2');
ALTER TABLE p ATTACH PARTITION q FOR VALUES FROM (50) TO (60);
SELECT tableoid::regclass, * FROM p WHERE a >= 50 ORDER BY id;
SELECT * FROM pg_partition_tree('p') ORDER BY relid::text;
-- Detach: a table of its own.
ALTER TABLE p DETACH PARTITION n;
SELECT tableoid::regclass, * FROM p WHERE a BETWEEN 10 AND 19;
SELECT * FROM n ORDER BY id;
INSERT INTO n VALUES (100, 100, 'free');
INSERT INTO n VALUES (3, 12, 'dup');
SELECT conname, contype, conislocal, coninhcount FROM pg_constraint WHERE conrelid = 'n'::regclass ORDER BY 1;
SELECT attname, attnotnull, attislocal, attinhcount, atthasdef FROM pg_attribute WHERE attrelid = 'n'::regclass AND attnum > 0 ORDER BY attnum;
SELECT c.relname, c.relispartition FROM pg_class c WHERE c.relname = 'n';
\d n
-- A partition made by CREATE ... PARTITION OF detached: the parent's defaults its own.
ALTER TABLE p DETACH PARTITION p1;
\d p1
INSERT INTO p1 (id, a) VALUES (50, 50) RETURNING *;
ALTER TABLE p ATTACH PARTITION p1 FOR VALUES FROM (0) TO (10);
DELETE FROM p1 WHERE id = 50;
ALTER TABLE p ATTACH PARTITION p1 FOR VALUES FROM (0) TO (10);
SELECT tableoid::regclass, * FROM p WHERE a < 10 ORDER BY id;
-- A partitioned partition detached: its partitions stay its.
ALTER TABLE p DETACH PARTITION q;
SELECT tableoid::regclass, * FROM q ORDER BY id;
SELECT * FROM pg_partition_tree('q') ORDER BY relid::text;
-- Errors.
ALTER TABLE p DETACH PARTITION n;
ALTER TABLE p DETACH PARTITION nope;
ALTER TABLE n DETACH PARTITION p1;
ALTER TABLE p DETACH PARTITION p1 FINALIZE;
BEGIN;
ALTER TABLE p DETACH PARTITION p1 CONCURRENTLY;
ROLLBACK;
ALTER TABLE p DETACH PARTITION p1 CONCURRENTLY;
-- A LIST and a HASH attached and detached.
CREATE TABLE l (k text, v int) PARTITION BY LIST (k);
CREATE TABLE la (k text, v int);
INSERT INTO la VALUES ('a', 1), ('b', 2);
ALTER TABLE l ATTACH PARTITION la FOR VALUES IN ('a');
DELETE FROM la WHERE k = 'b';
ALTER TABLE l ATTACH PARTITION la FOR VALUES IN ('a');
INSERT INTO l VALUES ('a', 3);
SELECT * FROM l ORDER BY v;
CREATE TABLE h (k int, v int) PARTITION BY HASH (k);
CREATE TABLE h0 PARTITION OF h FOR VALUES WITH (MODULUS 2, REMAINDER 0);
CREATE TABLE h1 PARTITION OF h FOR VALUES WITH (MODULUS 2, REMAINDER 1);
INSERT INTO h SELECT g, g FROM generate_series(1, 20) g;
ALTER TABLE h DETACH PARTITION h0;
ALTER TABLE h DETACH PARTITION h1;
SELECT count(*) FROM h;
ALTER TABLE h ATTACH PARTITION h0 FOR VALUES WITH (MODULUS 2, REMAINDER 1);
ALTER TABLE h ATTACH PARTITION h0 FOR VALUES WITH (MODULUS 2, REMAINDER 0);
ALTER TABLE h ATTACH PARTITION h1 FOR VALUES WITH (MODULUS 4, REMAINDER 1);
ALTER TABLE h ATTACH PARTITION h1 FOR VALUES WITH (MODULUS 2, REMAINDER 1);
SELECT count(*), sum(v) FROM h;
SELECT tableoid::regclass, count(*) FROM h GROUP BY 1 ORDER BY 1;
SELECT * FROM h WHERE k = 7;
-- A clustered table (a primary key of one integer) attached and detached.
CREATE TABLE c (id int PRIMARY KEY, v text) PARTITION BY RANGE (id);
CREATE TABLE c1 (id int PRIMARY KEY, v text);
INSERT INTO c1 SELECT g, 'v' || g FROM generate_series(1, 50) g;
ALTER TABLE c ATTACH PARTITION c1 FOR VALUES FROM (1) TO (100);
SELECT count(*), min(v), max(id) FROM c;
SELECT * FROM c WHERE id = 42;
INSERT INTO c VALUES (42, 'dup');
ALTER TABLE c DETACH PARTITION c1;
SELECT count(*), min(v), max(id) FROM c1;
SELECT * FROM c1 WHERE id = 42;
INSERT INTO c1 VALUES (42, 'dup');
INSERT INTO c1 VALUES (500, 'out');
ALTER TABLE c ATTACH PARTITION c1 FOR VALUES FROM (1) TO (100);
DELETE FROM c1 WHERE id = 500;
ALTER TABLE c ATTACH PARTITION c1 FOR VALUES FROM (1) TO (100);
SELECT count(*) FROM c;
-- Columns in another order (not here: a partition's columns are its
-- root's, in their order).
CREATE TABLE b11 (s text, a int NOT NULL, id int NOT NULL, CONSTRAINT p_chk CHECK (id > 0));
INSERT INTO b11 VALUES ('o', 35, 7);
ALTER TABLE p ATTACH PARTITION b11 FOR VALUES FROM (60) TO (70);
DROP TABLE b11;
-- A view's and a plain table's ATTACH.
CREATE VIEW vw AS SELECT 1 AS x;
ALTER TABLE vw ATTACH PARTITION c1 FOR VALUES FROM (1) TO (100);
ALTER TABLE vw DETACH PARTITION c1;
DROP SCHEMA p1d CASCADE;
