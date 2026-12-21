-- Series 10, T-R1 (docs/session-store-review.md): temporary relations with
-- savepoints not crossing their writes, errors in blocks, ON COMMIT with keys,
-- regular relations made from temporary ones, search_path with pg_temp.
CREATE TEMP TABLE t(k int PRIMARY KEY, v text);
INSERT INTO t VALUES (1, 'a');
CREATE TABLE r(k int);
-- a savepoint, temporary relations only read after it
BEGIN;
INSERT INTO t VALUES (2, 'b');
SAVEPOINT s1;
INSERT INTO r VALUES (1);
SELECT count(*) FROM t;
ROLLBACK TO s1;
SELECT count(*) FROM r;
COMMIT;
SELECT k FROM t ORDER BY k;
-- an error after a savepoint, temporary relations not written after it
BEGIN;
INSERT INTO t VALUES (3, 'c');
SAVEPOINT s2;
SELECT 1/0;
ROLLBACK TO s2;
INSERT INTO t VALUES (4, 'd');
COMMIT;
SELECT k FROM t ORDER BY k;
-- an error in a block that wrote temporary relations, then ROLLBACK
BEGIN;
INSERT INTO t VALUES (5, 'e');
INSERT INTO t VALUES (5, 'e');
INSERT INTO t VALUES (6, 'f');
ROLLBACK;
SELECT k FROM t ORDER BY k;
-- an error, then COMMIT (a rollback)
BEGIN;
INSERT INTO t VALUES (7, 'g');
SELECT 1/0;
COMMIT;
SELECT k FROM t ORDER BY k;
-- RELEASE
BEGIN;
SAVEPOINT s3;
INSERT INTO r VALUES (2);
RELEASE s3;
INSERT INTO t VALUES (8, 'h');
COMMIT;
SELECT k FROM t ORDER BY k;
SELECT count(*) FROM r;
-- ON COMMIT DELETE ROWS with an index and an error at commit time elsewhere
CREATE TEMP TABLE oc(k int PRIMARY KEY) ON COMMIT DELETE ROWS;
BEGIN;
INSERT INTO oc VALUES (1), (2);
INSERT INTO oc VALUES (1);
COMMIT;
BEGIN;
INSERT INTO oc VALUES (1), (2);
COMMIT;
INSERT INTO oc VALUES (1);
INSERT INTO oc VALUES (1);
SELECT count(*) FROM oc;
-- a temporary table made and written, then CREATE TABLE AS from it
BEGIN;
CREATE TEMP TABLE x AS SELECT g AS k FROM generate_series(1, 1000) g;
CREATE TABLE y AS SELECT k FROM x WHERE k % 2 = 0;
ROLLBACK;
SELECT count(*) FROM x;
SELECT count(*) FROM y;
CREATE TEMP TABLE x AS SELECT g AS k FROM generate_series(1, 1000) g;
CREATE TABLE y AS SELECT k FROM x WHERE k % 2 = 0;
SELECT count(*) FROM y;
-- UPDATE a regular table from a temporary one, rollback
BEGIN;
UPDATE y SET k = -k WHERE k IN (SELECT k FROM x WHERE k < 100);
DELETE FROM x WHERE k < 500;
ROLLBACK;
SELECT count(*) FROM y WHERE k < 0;
SELECT count(*) FROM x;
-- a temporary table's name taken by a regular one in another schema, both written
CREATE SCHEMA sc;
CREATE TABLE sc.t(k int);
BEGIN;
INSERT INTO sc.t VALUES (1);
INSERT INTO t VALUES (9, 'i');
DROP TABLE sc.t;
ROLLBACK;
SELECT count(*) FROM sc.t;
SELECT count(*) FROM t;
-- pg_temp in search_path explicitly first and last
SET search_path = pg_temp, public;
CREATE TABLE z(k int);
SELECT count(*) FROM z;
SET search_path = public, pg_temp;
CREATE TABLE t(k int);
SELECT count(*) FROM t;
SELECT count(*) FROM pg_temp.t;
RESET search_path;
