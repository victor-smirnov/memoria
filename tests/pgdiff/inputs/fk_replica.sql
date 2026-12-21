-- session_replication_role = replica: the foreign keys' checks and actions do
-- not run (PostgreSQL's RI triggers are ENABLE ORIGIN); a deferred check queued
-- before stays; TRUNCATE's check is not a trigger's. A test harness's reset
-- deletes the written tables in any order this way.
CREATE TABLE fp (id int PRIMARY KEY);
CREATE TABLE fc (id int PRIMARY KEY, p int REFERENCES fp ON DELETE CASCADE);
CREATE TABLE fr (id int PRIMARY KEY, p int REFERENCES fp ON DELETE RESTRICT);
CREATE TABLE fd (p int REFERENCES fp DEFERRABLE INITIALLY DEFERRED);
INSERT INTO fp VALUES (1), (2);
INSERT INTO fc VALUES (1, 1);
INSERT INTO fr VALUES (1, 2);
BEGIN;
SET LOCAL session_replication_role = replica;
INSERT INTO fc VALUES (2, 99);
DELETE FROM fp WHERE id = 1;
DELETE FROM fp WHERE id = 2;
INSERT INTO fd VALUES (77);
UPDATE fr SET p = 55;
SELECT * FROM fc ORDER BY 1;
COMMIT;
SHOW session_replication_role;
SELECT * FROM fp;
SELECT * FROM fr;
SELECT * FROM fd;
INSERT INTO fc VALUES (3, 98);
BEGIN;
INSERT INTO fd VALUES (88);
SET LOCAL session_replication_role = replica;
COMMIT;
TRUNCATE fp;
SET session_replication_role = replica;
TRUNCATE fp;
DELETE FROM fp;
INSERT INTO fr VALUES (2, 1000);
RESET session_replication_role;
DELETE FROM fr WHERE id = 2;
UPDATE fr SET p = 56;
DROP TABLE fc, fr, fd, fp;
