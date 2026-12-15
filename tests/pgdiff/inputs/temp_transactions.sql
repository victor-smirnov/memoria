-- Series 10, T-R1 (docs/session-store-review.md): temporary relations against
-- transactions: both stores' commit and rollback, DDL, ON COMMIT, READ ONLY,
-- shadowing, views, a WITH HOLD cursor, DISCARD, spills in a rolled back block.
-- rollback of a creation and of writes
BEGIN;
CREATE TEMP TABLE a(k int PRIMARY KEY, v text);
INSERT INTO a VALUES (1, 'x');
ROLLBACK;
SELECT count(*) FROM a;
CREATE TEMP TABLE a(k int PRIMARY KEY, v text);
BEGIN;
INSERT INTO a SELECT g, md5(g::text) FROM generate_series(1, 20000) g;
SELECT count(*) FROM a;
ROLLBACK;
SELECT count(*) FROM a;
INSERT INTO a VALUES (1, 'one'), (2, 'two');
-- an error in the middle of a statement
INSERT INTO a SELECT g, 'n' FROM generate_series(3, 10) g UNION ALL SELECT 1, 'dup';
SELECT k, v FROM a ORDER BY k;
BEGIN;
UPDATE a SET v = 'u' WHERE k = 1;
INSERT INTO a VALUES (2, 'dup');
SELECT 1;
ROLLBACK;
SELECT k, v FROM a ORDER BY k;
-- with a regular table in one transaction
CREATE TABLE r(k int PRIMARY KEY);
BEGIN;
INSERT INTO r VALUES (1);
INSERT INTO a VALUES (3, 'three');
INSERT INTO r VALUES (1);
COMMIT;
SELECT count(*) FROM r;
SELECT count(*) FROM a;
BEGIN;
INSERT INTO r SELECT k FROM a;
DELETE FROM a;
COMMIT;
SELECT count(*) FROM r;
SELECT count(*) FROM a;
-- DDL rolled back
INSERT INTO a VALUES (5, 'five');
BEGIN;
ALTER TABLE a ADD COLUMN w int DEFAULT 7;
SELECT * FROM a;
ROLLBACK;
SELECT * FROM a;
BEGIN;
TRUNCATE a;
ROLLBACK;
SELECT count(*) FROM a;
BEGIN;
DROP TABLE a;
ROLLBACK;
SELECT count(*) FROM a;
BEGIN;
CREATE INDEX a_v ON a(v);
ROLLBACK;
CREATE INDEX a_v ON a(v);
SELECT k FROM a WHERE v = 'five';
BEGIN;
ALTER TABLE a RENAME TO b;
SELECT count(*) FROM b;
ROLLBACK;
SELECT count(*) FROM a;
-- ON COMMIT
BEGIN;
CREATE TEMP TABLE oc(k int) ON COMMIT DELETE ROWS;
INSERT INTO oc VALUES (1);
SELECT count(*) FROM oc;
COMMIT;
SELECT count(*) FROM oc;
INSERT INTO oc VALUES (1);
SELECT count(*) FROM oc;
BEGIN;
INSERT INTO oc VALUES (2);
ROLLBACK;
SELECT count(*) FROM oc;
BEGIN;
CREATE TEMP TABLE od(k int) ON COMMIT DROP;
INSERT INTO od VALUES (1);
COMMIT;
SELECT count(*) FROM od;
BEGIN;
CREATE TEMP TABLE od(k int) ON COMMIT DROP;
ROLLBACK;
SELECT count(*) FROM od;
CREATE TEMP TABLE od(k int) ON COMMIT DROP;
SELECT count(*) FROM od;
-- READ ONLY
BEGIN READ ONLY;
INSERT INTO a VALUES (6, 'six');
INSERT INTO r VALUES (99);
ROLLBACK;
SELECT count(*) FROM a;
BEGIN READ ONLY;
CREATE TEMP TABLE ro(k int);
ROLLBACK;
-- shadowing
CREATE TABLE s(k int);
INSERT INTO s VALUES (1);
CREATE TEMP TABLE s(k int);
SELECT count(*) FROM s;
SELECT count(*) FROM public.s;
DROP TABLE s;
SELECT count(*) FROM s;
-- sequences in a temporary table
CREATE TEMP TABLE q(id serial, v int);
BEGIN;
INSERT INTO q(v) VALUES (1), (2);
ROLLBACK;
INSERT INTO q(v) VALUES (3);
SELECT id, v FROM q;
-- views
CREATE TEMP VIEW av AS SELECT k FROM a;
SELECT count(*) FROM av;
CREATE VIEW rv AS SELECT k FROM a;
SELECT count(*) FROM rv;
DROP TABLE a;
DROP TABLE a CASCADE;
SELECT count(*) FROM av;
-- a WITH HOLD cursor over a temporary table, the table dropped
CREATE TEMP TABLE c(k int);
INSERT INTO c SELECT generate_series(1, 5);
BEGIN;
DECLARE cur CURSOR WITH HOLD FOR SELECT k FROM c ORDER BY k;
FETCH 2 FROM cur;
COMMIT;
DROP TABLE c;
FETCH ALL FROM cur;
CLOSE cur;
-- DISCARD
BEGIN;
CREATE TEMP TABLE dd(k int);
DISCARD TEMP;
ROLLBACK;
CREATE TEMP TABLE dd(k int);
INSERT INTO dd VALUES (1);
DISCARD TEMP;
SELECT count(*) FROM dd;
CREATE TEMP TABLE dd(k int);
SELECT count(*) FROM dd;
-- a large transaction of temporary writes with spills
SET work_mem = '64kB';
CREATE TEMP TABLE big(k int, m text);
BEGIN;
INSERT INTO big SELECT g, md5(g::text) FROM generate_series(1, 100000) g ORDER BY md5(g::text);
UPDATE big SET m = upper(m) WHERE k IN (SELECT k FROM big ORDER BY m LIMIT 50000);
SELECT count(*), count(DISTINCT m) FROM big;
ROLLBACK;
SELECT count(*) FROM big;
INSERT INTO big SELECT g, md5(g::text) FROM generate_series(1, 100000) g;
SELECT count(*) FROM (SELECT DISTINCT m FROM big) x;
RESET work_mem;
