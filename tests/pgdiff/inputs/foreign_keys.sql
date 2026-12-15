-- Foreign keys, FK1 (docs/sql-foreign-keys-design.md): checks of both sides,
-- the DDL's errors, dependencies, the catalog's rows.
CREATE TABLE p (id int PRIMARY KEY, name text UNIQUE);
CREATE TABLE c (id int PRIMARY KEY, pid int REFERENCES p, pname text REFERENCES p(name));
INSERT INTO p VALUES (1, 'a'), (2, 'b');
INSERT INTO c VALUES (10, 1, 'a'), (11, NULL, NULL);
INSERT INTO c VALUES (12, 3, NULL);
UPDATE c SET pname = 'z' WHERE id = 10;
INSERT INTO c VALUES (10, 7, NULL) ON CONFLICT (id) DO UPDATE SET pid = excluded.pid;
INSERT INTO c VALUES (10, 2, NULL) ON CONFLICT (id) DO UPDATE SET pid = excluded.pid;
SELECT * FROM c ORDER BY id;
DELETE FROM p WHERE id = 2;
DELETE FROM p WHERE id = 1;
UPDATE p SET id = id + 10 WHERE id = 2;
UPDATE p SET id = id - 10 WHERE id = 12;
SELECT * FROM c ORDER BY id;
UPDATE p SET name = 'q' WHERE id = 1;
CREATE TABLE tree (id int PRIMARY KEY, up int REFERENCES tree);
INSERT INTO tree VALUES (2, 1), (1, NULL), (3, 2);
INSERT INTO tree VALUES (4, 4), (5, 6);
DELETE FROM tree WHERE id = 2;
DELETE FROM tree;
CREATE TABLE m (a int, b int, PRIMARY KEY (a, b));
CREATE TABLE mc (x int, y int, FOREIGN KEY (y, x) REFERENCES m (b, a) MATCH FULL);
INSERT INTO m VALUES (1, 2);
INSERT INTO mc VALUES (1, 2), (NULL, NULL);
INSERT INTO mc VALUES (2, 1);
INSERT INTO mc VALUES (NULL, 2);
DELETE FROM m;
CREATE TABLE ms (x int, y int, FOREIGN KEY (x, y) REFERENCES m);
INSERT INTO ms VALUES (9, NULL), (1, 2);
INSERT INTO ms VALUES (2, 1);
CREATE TABLE n (v bigint REFERENCES p, w numeric REFERENCES p);
CREATE TABLE n (v bigint REFERENCES p, w varchar REFERENCES p(name), d date, t timestamp);
INSERT INTO n VALUES (1, 'a');
INSERT INTO n VALUES (3000000000, NULL);
CREATE TABLE nk (k numeric PRIMARY KEY, f float8 UNIQUE, ts timestamp UNIQUE);
CREATE TABLE nr (i int REFERENCES nk, j int REFERENCES nk(f), d date REFERENCES nk(ts), x float8 REFERENCES nk);
CREATE TABLE nr (d timestamptz REFERENCES nk(ts));
CREATE TABLE nr (d text REFERENCES nk(ts));
INSERT INTO nk VALUES (1.5, 2, '2020-01-01');
INSERT INTO nr VALUES ('2020-01-01');
INSERT INTO nr VALUES ('2020-01-02');
CREATE TABLE e (id int REFERENCES p (id, id));
CREATE TABLE e (id int REFERENCES p ON UPDATE SET NULL (id));
CREATE TABLE e (id int REFERENCES p ON UPDATE SET DEFAULT (id));
CREATE TABLE e (id int REFERENCES p INITIALLY DEFERRED INITIALLY IMMEDIATE);
CREATE TABLE re (id int REFERENCES p ON UPDATE RESTRICT ON DELETE RESTRICT);
INSERT INTO re VALUES (1);
UPDATE p SET id = 7 WHERE id = 1;
-- the DDL's errors
CREATE TABLE np (id int);
CREATE VIEW v AS SELECT 1 AS id;
CREATE TABLE e (id int REFERENCES nope);
CREATE TABLE e (id int REFERENCES v);
CREATE TABLE e (id int REFERENCES np);
CREATE TABLE e (id int REFERENCES p (id, name));
CREATE TABLE e (id int REFERENCES c (pid));
CREATE TABLE e (id int REFERENCES p (nope));
CREATE TABLE e (id int, FOREIGN KEY (nope) REFERENCES p);
CREATE TABLE e (a int, b int, FOREIGN KEY (a, b) REFERENCES p);
CREATE TABLE e (t text REFERENCES p);
CREATE TABLE e (id int CONSTRAINT x REFERENCES p, CONSTRAINT x CHECK (id > 0));
CREATE TABLE e (id int REFERENCES p MATCH PARTIAL);
CREATE TABLE e (id int REFERENCES p INITIALLY DEFERRED NOT DEFERRABLE);
CREATE TABLE e (id int REFERENCES p DEFERRABLE NOT DEFERRABLE);
CREATE TEMP TABLE tq (id int REFERENCES p);
-- ALTER TABLE
CREATE TABLE a (id int);
INSERT INTO a VALUES (1), (5);
ALTER TABLE a ADD CONSTRAINT a_fk FOREIGN KEY (id) REFERENCES p;
ALTER TABLE a ADD CONSTRAINT a_fk FOREIGN KEY (id) REFERENCES p NOT VALID;
SELECT conname, convalidated, pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'a_fk';
INSERT INTO a VALUES (6);
ALTER TABLE a VALIDATE CONSTRAINT a_fk;
DELETE FROM a WHERE id = 5;
ALTER TABLE a VALIDATE CONSTRAINT a_fk;
SELECT conname, convalidated FROM pg_constraint WHERE conname = 'a_fk';
ALTER TABLE a DROP CONSTRAINT a_fk;
ALTER TABLE a DROP CONSTRAINT a_fk;
ALTER TABLE a DROP CONSTRAINT IF EXISTS a_fk;
ALTER TABLE a VALIDATE CONSTRAINT nope;
ALTER TABLE a ADD COLUMN pid int REFERENCES p;
ALTER TABLE a ADD COLUMN qid int DEFAULT 5 REFERENCES p;
ALTER TABLE a ADD COLUMN rid int DEFAULT 1 REFERENCES p;
ALTER TABLE a ADD FOREIGN KEY (id) REFERENCES p;
-- the catalog
SELECT conname, contype, confrelid::regclass, conkey, confkey, confupdtype, confdeltype, confmatchtype,
       condeferrable, condeferred, conindid::regclass
  FROM pg_constraint WHERE contype = 'f' ORDER BY conname;
SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'f' ORDER BY conname;
SELECT constraint_name, unique_constraint_name, match_option, update_rule, delete_rule
  FROM information_schema.referential_constraints ORDER BY constraint_name;
SELECT constraint_name, table_name, column_name, ordinal_position, position_in_unique_constraint
  FROM information_schema.key_column_usage WHERE table_name IN ('mc', 'c') ORDER BY 1, 4;
SELECT constraint_name, constraint_type, is_deferrable FROM information_schema.table_constraints
  WHERE constraint_type = 'FOREIGN KEY' ORDER BY 1;
-- dependencies
DROP TABLE p;
DROP TABLE m;
TRUNCATE m;
TRUNCATE m, mc, ms;
TRUNCATE p CASCADE;
ALTER TABLE p DROP COLUMN name;
ALTER TABLE p RENAME TO pp;
ALTER TABLE pp RENAME COLUMN id TO ident;
SELECT conname, pg_get_constraintdef(oid) FROM pg_constraint WHERE contype = 'f' ORDER BY conname;
ALTER TABLE c DROP COLUMN pid;
SELECT conname FROM pg_constraint WHERE contype = 'f' ORDER BY conname;
DROP TABLE pp CASCADE;
SELECT conname FROM pg_constraint WHERE contype = 'f' ORDER BY conname;
