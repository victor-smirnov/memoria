-- P1c1 (docs/sql-fts-extensions-design.md): a partition's own column options
-- and CHECK constraints: CREATE TABLE ... PARTITION OF p (...), the leaf's
-- checks and their errors, defaults, ALTER TABLE of a partition and of the
-- partitioned table, pg_attribute, pg_attrdef, pg_constraint, psql's \d.
CREATE SCHEMA p1c_c1;
SET search_path = p1c_c1;
CREATE TABLE parted (a text, b int NOT NULL DEFAULT 0, c int DEFAULT 5, CONSTRAINT check_a CHECK (length(a) > 0)) PARTITION BY LIST (a);
CREATE TABLE part_a PARTITION OF parted FOR VALUES IN ('a');
SELECT attname, attnotnull, attislocal, attinhcount FROM pg_attribute WHERE attrelid = 'part_a'::regclass and attnum > 0 ORDER BY attnum;
SELECT conname, contype, conislocal, coninhcount, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'part_a'::regclass ORDER BY conname;
CREATE TABLE part_b PARTITION OF parted (b NOT NULL, b DEFAULT 1) FOR VALUES IN ('b');
CREATE TABLE part_b PARTITION OF parted (x DEFAULT 1) FOR VALUES IN ('b');
CREATE TABLE part_b PARTITION OF parted (b NOT NULL DEFAULT 1, c CHECK (c < 100), CONSTRAINT check_a CHECK (length(a) > 0), CONSTRAINT check_b CHECK (b >= 0)) FOR VALUES IN ('b');
SELECT conname, contype, conislocal, coninhcount, pg_get_constraintdef(oid) FROM pg_constraint WHERE conrelid = 'part_b'::regclass ORDER BY conname;
SELECT attname, attnotnull, attislocal, attinhcount FROM pg_attribute WHERE attrelid = 'part_b'::regclass and attnum > 0 ORDER BY attnum;
SELECT adrelid::regclass, pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid IN ('parted'::regclass, 'part_a'::regclass, 'part_b'::regclass) ORDER BY 1, 2;
INSERT INTO part_b (a) VALUES ('b') RETURNING *;
INSERT INTO parted (a) VALUES ('b') RETURNING *;
INSERT INTO part_a (a) VALUES ('a') RETURNING *;
INSERT INTO parted VALUES ('b', -1);
INSERT INTO part_b VALUES ('b', -1);
INSERT INTO parted VALUES ('b', 1, 200);
INSERT INTO parted VALUES ('b', null);
INSERT INTO part_b VALUES ('a', null);
INSERT INTO part_b VALUES ('a', 1);
INSERT INTO parted VALUES ('', 1);
INSERT INTO parted VALUES ('z', null);
UPDATE parted SET c = 300 WHERE a = 'b';
UPDATE part_a SET a = 'b', c = 300;
UPDATE parted SET a = 'b', c = 300 WHERE a = 'a';
\d part_b
\d+ part_b
ALTER TABLE parted ADD CONSTRAINT check_c CHECK (c > 0);
ALTER TABLE part_b ADD CONSTRAINT check_c CHECK (c > 0);
SELECT conname, contype, conislocal, coninhcount FROM pg_constraint WHERE conrelid = 'part_b'::regclass ORDER BY conname;
ALTER TABLE part_b DROP CONSTRAINT check_a;
ALTER TABLE part_b DROP CONSTRAINT part_b_c_check;
INSERT INTO parted VALUES ('b', 1, 200) RETURNING *;
ALTER TABLE part_b ADD CONSTRAINT part_b_c_check CHECK (c < 100);
DELETE FROM part_b WHERE c >= 100;
ALTER TABLE part_b ADD CONSTRAINT part_b_c_check CHECK (c < 100);
ALTER TABLE part_b ADD CONSTRAINT nv CHECK (c < 10) NOT VALID;
SELECT conname, convalidated FROM pg_constraint WHERE conrelid = 'part_b'::regclass AND contype = 'c' ORDER BY conname;
ALTER TABLE part_b VALIDATE CONSTRAINT nv;
ALTER TABLE part_b DROP CONSTRAINT nv;
ALTER TABLE part_b ALTER COLUMN c SET DEFAULT 7;
ALTER TABLE part_a ALTER COLUMN c DROP DEFAULT;
INSERT INTO part_b (a) VALUES ('b') RETURNING *;
INSERT INTO part_a (a) VALUES ('a') RETURNING *;
ALTER TABLE part_a ALTER COLUMN b DROP NOT NULL;
ALTER TABLE part_a ALTER COLUMN c SET NOT NULL;
INSERT INTO parted VALUES ('a', 1, null);
ALTER TABLE part_a ALTER COLUMN c DROP NOT NULL;
INSERT INTO parted VALUES ('a', 1, null) RETURNING *;
ALTER TABLE parted ALTER COLUMN c SET NOT NULL;
DELETE FROM parted WHERE c IS NULL;
ALTER TABLE parted ALTER COLUMN c SET NOT NULL;
SELECT conname, contype, conislocal, coninhcount FROM pg_constraint WHERE conrelid = 'part_a'::regclass ORDER BY conname;
ALTER TABLE part_a ALTER COLUMN c DROP NOT NULL;
ALTER TABLE parted ALTER COLUMN c DROP NOT NULL;
ALTER TABLE parted RENAME COLUMN c TO cc;
\d part_b
ALTER TABLE parted DROP COLUMN cc;
\d part_b
SELECT * FROM parted ORDER BY 1, 2;
ALTER TABLE parted DROP CONSTRAINT check_a;
SELECT conname, contype, conislocal, coninhcount FROM pg_constraint WHERE conrelid = 'part_b'::regclass ORDER BY conname;
CREATE TABLE pc (a int, b text COLLATE "C") PARTITION BY RANGE (a);
CREATE TABLE pc1 PARTITION OF pc (b COLLATE "POSIX") FOR VALUES FROM (1) TO (2);
CREATE TABLE pc1 PARTITION OF pc (b COLLATE "C") FOR VALUES FROM (1) TO (2);
CREATE TABLE pc2 PARTITION OF pc (a CHECK (a > 1), PRIMARY KEY (a)) FOR VALUES FROM (2) TO (3);
CREATE TABLE pl (a int, b int) PARTITION BY LIST (a);
CREATE TABLE pl1 PARTITION OF pl (b NOT NULL, CONSTRAINT bpos CHECK (b > 0)) FOR VALUES IN (1, 2) PARTITION BY LIST (b);
CREATE TABLE pl11 PARTITION OF pl1 (CONSTRAINT bsmall CHECK (b < 10)) FOR VALUES IN (1, 2, 3, 50);
INSERT INTO pl VALUES (1, 50);
INSERT INTO pl VALUES (1, null);
INSERT INTO pl1 VALUES (1, -1);
INSERT INTO pl11 VALUES (1, 3) RETURNING tableoid::regclass, *;
UPDATE pl11 SET b = DEFAULT RETURNING *;
UPDATE pl SET b = 5 RETURNING tableoid::regclass, *;
CREATE TABLE pd (a int, b int DEFAULT 1, c text DEFAULT 'x') PARTITION BY LIST (a);
CREATE TABLE pd1 PARTITION OF pd (b DEFAULT 10, c WITH OPTIONS DEFAULT 'one') FOR VALUES IN (1) PARTITION BY LIST (b);
CREATE TABLE pd1a PARTITION OF pd1 (c DEFAULT 'leaf') FOR VALUES IN (10, 11);
INSERT INTO pd1a (a) VALUES (1) RETURNING *;
INSERT INTO pd1 (a) VALUES (1) RETURNING tableoid::regclass, *;
INSERT INTO pd (a, b) VALUES (1, 11) RETURNING tableoid::regclass, *;
COPY pd1a (a) FROM STDIN;
1
\.
SELECT tableoid::regclass, * FROM pd ORDER BY 2, 3, 4;
ALTER TABLE pd ALTER COLUMN c SET DEFAULT 'all';
INSERT INTO pd1a (a) VALUES (1) RETURNING *;
ALTER TABLE pd1a ALTER COLUMN c DROP DEFAULT;
INSERT INTO pd1a (a, b) VALUES (1, 11) RETURNING *;
SELECT adrelid::regclass, adnum, pg_get_expr(adbin, adrelid) FROM pg_attrdef WHERE adrelid::regclass::text LIKE 'pd%' ORDER BY 1, 2;
ALTER TABLE pd1 ADD CONSTRAINT bc CHECK (b < 11) NOT VALID;
INSERT INTO pd (a, b) VALUES (1, 11);
ALTER TABLE pd1 VALIDATE CONSTRAINT bc;
DELETE FROM pd WHERE b = 11;
ALTER TABLE pd1 VALIDATE CONSTRAINT bc;
ALTER TABLE pd1 RENAME CONSTRAINT bc TO bc2;
ALTER TABLE pd1a RENAME CONSTRAINT bc2 TO bc3;
ALTER TABLE pd1a DROP CONSTRAINT bc2;
ALTER TABLE pd1 DROP CONSTRAINT IF EXISTS nope;
SELECT conname, conrelid::regclass, convalidated, conislocal, coninhcount FROM pg_constraint WHERE conrelid::regclass::text LIKE 'pd%' ORDER BY 2, 1;
SELECT conname, conrelid::regclass, conislocal, coninhcount FROM pg_constraint WHERE conrelid IN ('pl1'::regclass, 'pl11'::regclass) ORDER BY 2, 1;
\d pl11
DROP SCHEMA p1c_c1 CASCADE;
