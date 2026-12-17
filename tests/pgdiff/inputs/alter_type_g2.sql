-- G2 (docs/sql-pg-gaps-design.md): ALTER TABLE ... ALTER COLUMN ... TYPE.
CREATE TABLE t (a int, b text, c numeric(6,2) DEFAULT 1.5, d int DEFAULT 7);
INSERT INTO t VALUES (1, '10', 1.25, 1), (2, '20', 2.5, 2), (3, NULL, NULL, NULL);
ALTER TABLE t ALTER COLUMN a TYPE bigint;
ALTER TABLE t ALTER a SET DATA TYPE numeric(10,1);
SELECT * FROM t ORDER BY a;
SELECT attname, format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 ORDER BY attnum;
-- no assignment cast: USING
ALTER TABLE t ALTER b TYPE int;
ALTER TABLE t ALTER b TYPE int USING b::int;
ALTER TABLE t ALTER b TYPE int USING b || 'x';
ALTER TABLE t ALTER b TYPE text USING (b * 2)::text || '!';
SELECT * FROM t ORDER BY a;
ALTER TABLE t ALTER b TYPE int USING 'x';
ALTER TABLE t ALTER b TYPE varchar(2);
ALTER TABLE t ALTER b TYPE varchar(3);
SELECT b, pg_typeof(b) FROM t ORDER BY a;
-- the default converted
ALTER TABLE t ALTER c TYPE int;
INSERT INTO t (a) VALUES (4);
SELECT * FROM t ORDER BY a;
ALTER TABLE t ALTER d TYPE date;
ALTER TABLE t ALTER d TYPE boolean USING d > 1;
ALTER TABLE t ALTER d DROP DEFAULT, ALTER d TYPE boolean USING d > 1;
SELECT a, d FROM t ORDER BY a;
-- checks, NOT NULL, keys
CREATE TABLE k (id numeric PRIMARY KEY, v real UNIQUE, w int CHECK (w < 100));
INSERT INTO k VALUES (1.4, 1.1, 10), (1.2, 1.2, 20), (3, 3.3, 30);
ALTER TABLE k ALTER id TYPE int;
ALTER TABLE k ALTER v TYPE int;
ALTER TABLE k ALTER w TYPE int USING w * 4;
ALTER TABLE k ALTER w TYPE int USING w * 3;
ALTER TABLE k ALTER w TYPE text USING w::text;
DELETE FROM k WHERE id = 1.2;
ALTER TABLE k ALTER id TYPE int;
INSERT INTO k VALUES (1, 9, '9');
INSERT INTO k VALUES (2, 9, '9');
SELECT * FROM k ORDER BY id;
SELECT * FROM k WHERE id = 3;
ALTER TABLE k ALTER id TYPE json USING to_json(id);
-- views, foreign keys
CREATE TABLE v0 (a int, b int);
CREATE VIEW vv AS SELECT a FROM v0;
ALTER TABLE v0 ALTER a TYPE bigint;
ALTER TABLE v0 ALTER b TYPE bigint;
CREATE TABLE par (id int PRIMARY KEY);
CREATE TABLE chi (pid int REFERENCES par);
INSERT INTO par VALUES (1);
INSERT INTO chi VALUES (1);
ALTER TABLE chi ALTER pid TYPE bigint;
ALTER TABLE chi ALTER pid TYPE text;
ALTER TABLE par ALTER id TYPE text;
ALTER TABLE par ALTER id TYPE bigint;
INSERT INTO chi VALUES (2);
SELECT * FROM chi;
-- identity, errors
CREATE TABLE idt (i int GENERATED ALWAYS AS IDENTITY, x int);
ALTER TABLE idt ALTER i TYPE bigint;
ALTER TABLE idt ALTER i TYPE text;
ALTER TABLE idt ALTER nosuch TYPE int;
ALTER TABLE idt ALTER x TYPE nosuchtype;
ALTER TABLE idt ALTER x TYPE serial;
INSERT INTO idt (x) VALUES (1);
SELECT * FROM idt;
-- a column named type or data
CREATE TABLE ty (type int, data text);
ALTER TABLE ty ALTER type TYPE bigint, ALTER COLUMN data SET DATA TYPE varchar(5);
SELECT attname, format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 'ty'::regclass AND attnum > 0 ORDER BY attnum;
