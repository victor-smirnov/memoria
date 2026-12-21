--
-- H-R1 (docs/pg-gaps-cluster-review.md): UPDATE ... FROM, DELETE ... USING,
-- MERGE and data-modifying WITH against hostile statements.
--

CREATE TABLE t (id int PRIMARY KEY, v int, note text);
CREATE TABLE s (id int, v int);
INSERT INTO t SELECT g, g * 10, 'n' || g FROM generate_series(1, 6) g;
INSERT INTO s VALUES (1, 100), (1, 101), (2, 200), (3, NULL), (7, 700), (NULL, 0);

-- A target row joined to two source rows: PostgreSQL updates it once (with one of them).
BEGIN;
UPDATE t SET v = s.v FROM s WHERE s.id = t.id AND t.id = 2 RETURNING t.id, t.v, s.id;
SELECT id, v FROM t ORDER BY id;
ROLLBACK;
BEGIN;
UPDATE t SET v = -1 FROM s WHERE s.id = t.id RETURNING t.id, t.v;
SELECT count(*) FROM t WHERE v = -1;
ROLLBACK;

-- The target in FROM again (a self-join), aliases, the target's name hidden by an alias.
BEGIN;
UPDATE t AS a SET v = b.v + 1 FROM t AS b WHERE b.id = a.id + 1 RETURNING a.id, a.v;
ROLLBACK;
UPDATE t SET v = 1 FROM t WHERE t.id = 1;
UPDATE t AS a SET v = 1 WHERE t.id = 1;
UPDATE t AS a SET a.v = 1 WHERE a.id = 1;
DELETE FROM t AS a USING t AS b WHERE false;

-- FROM with LATERAL, a subquery, VALUES, a function; references to the target inside them.
BEGIN;
UPDATE t SET v = x.n FROM (VALUES (1, 11), (2, 22)) AS x(id, n) WHERE x.id = t.id RETURNING *;
UPDATE t SET v = g FROM generate_series(3, 4) g WHERE g = t.id RETURNING t.*, g;
UPDATE t SET v = l.m FROM s, LATERAL (SELECT max(v) AS m FROM s s2 WHERE s2.id = s.id) l
  WHERE s.id = t.id AND t.id = 1 RETURNING t.id, t.v;
ROLLBACK;
UPDATE t SET v = 0 FROM LATERAL (SELECT t.v) l;
UPDATE t SET v = 0 FROM s JOIN s s3 ON s3.id = t.id;

-- NULL keys never join; a source row joining no target changes nothing.
BEGIN;
UPDATE t SET note = 'null?' FROM s WHERE s.id = t.id AND s.v IS NULL RETURNING t.id, t.note;
DELETE FROM t USING s WHERE s.id IS NOT DISTINCT FROM NULL AND t.id = s.id RETURNING *;
ROLLBACK;

-- DELETE ... USING with duplicates: a row deleted once, RETURNING with the source's columns.
BEGIN;
DELETE FROM t USING s WHERE s.id = t.id RETURNING t.id, s.v;
SELECT count(*) FROM t;
ROLLBACK;

-- The SET list's forms with FROM: a row of columns, a subquery, DEFAULT.
BEGIN;
UPDATE t SET (v, note) = (s.v, 'x' || s.id) FROM s WHERE s.id = t.id AND t.id = 3 RETURNING t.*;
UPDATE t SET (v, note) = (SELECT s.v, 'y' FROM s WHERE s.id = 7) FROM s WHERE s.id = t.id AND t.id = 2 RETURNING t.*;
UPDATE t SET v = DEFAULT FROM s WHERE s.id = t.id AND t.id = 3 RETURNING t.*;
ROLLBACK;

-- Aggregates and window functions in UPDATE's SET or WHERE: errors.
UPDATE t SET v = count(*) FROM s WHERE s.id = t.id;
UPDATE t SET v = 1 FROM s WHERE row_number() OVER () = 1;
DELETE FROM t USING s WHERE sum(s.v) > 0;

-- A key changed to collide through FROM: the unique check.
BEGIN;
UPDATE t SET id = s.id FROM s WHERE s.id = 2 AND t.id = 3;
ROLLBACK;

-- Constraints and triggers through FROM.
CREATE TABLE c (id int PRIMARY KEY, v int CHECK (v >= 0));
INSERT INTO c VALUES (1, 1), (2, 2);
UPDATE c SET v = s.v - 1000 FROM s WHERE s.id = c.id;
CREATE TABLE log (what text);
CREATE FUNCTION trg() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN
  INSERT INTO log VALUES (TG_OP || ' ' || TG_LEVEL || ' ' || coalesce(NEW.id::text, OLD.id::text));
  RETURN coalesce(NEW, OLD);
END $$;
CREATE TRIGGER c_row BEFORE UPDATE OR DELETE ON c FOR EACH ROW EXECUTE FUNCTION trg();
BEGIN;
UPDATE c SET v = s.v FROM s WHERE s.id = c.id;
DELETE FROM c USING s WHERE s.id = c.id;
SELECT what, count(*) FROM log GROUP BY what ORDER BY what;
ROLLBACK;

--
-- MERGE
--
CREATE TABLE tgt (id int PRIMARY KEY, v int, n text DEFAULT 'def');
INSERT INTO tgt VALUES (1, 1, 'a'), (2, 2, 'b'), (3, 3, 'c');

-- A target row matched twice: 21000.
MERGE INTO tgt USING s ON s.id = tgt.id WHEN MATCHED THEN UPDATE SET v = s.v;
MERGE INTO tgt USING s ON s.id = tgt.id WHEN MATCHED THEN DELETE;
-- ... but DO NOTHING is fine.
MERGE INTO tgt USING s ON s.id = tgt.id WHEN MATCHED THEN DO NOTHING;

-- Every action, conditions in order, the first that holds.
BEGIN;
MERGE INTO tgt t USING (VALUES (1, 10), (2, 20), (4, 40), (5, NULL)) AS v(id, x) ON t.id = v.id
  WHEN MATCHED AND v.x > 15 THEN DELETE
  WHEN MATCHED THEN UPDATE SET v = v.x
  WHEN NOT MATCHED AND v.x IS NULL THEN DO NOTHING
  WHEN NOT MATCHED THEN INSERT VALUES (v.id, v.x)
  RETURNING merge_action(), t.*, v.*;
SELECT * FROM tgt ORDER BY id;
ROLLBACK;

-- NOT MATCHED BY SOURCE, with a condition, DELETE and UPDATE.
BEGIN;
MERGE INTO tgt t USING (VALUES (1)) AS v(id) ON t.id = v.id
  WHEN NOT MATCHED BY SOURCE AND t.id = 2 THEN DELETE
  WHEN NOT MATCHED BY SOURCE THEN UPDATE SET v = -t.v
  RETURNING merge_action(), t.id, t.v, v.id;
SELECT * FROM tgt ORDER BY id;
ROLLBACK;

-- INSERT forms: DEFAULT VALUES, column lists, OVERRIDING, a column missing.
BEGIN;
MERGE INTO tgt USING (VALUES (8)) AS v(id) ON false WHEN NOT MATCHED THEN INSERT DEFAULT VALUES;
MERGE INTO tgt USING (VALUES (9)) AS v(id) ON false WHEN NOT MATCHED THEN INSERT (id) VALUES (v.id) RETURNING *;
MERGE INTO tgt USING (VALUES (10)) AS v(id) ON false WHEN NOT MATCHED THEN INSERT (n, id) VALUES (DEFAULT, v.id) RETURNING *;
ROLLBACK;

-- Errors: a target column in INSERT's values, a source column in NOT MATCHED BY SOURCE,
-- UPDATE of the join key, unknown columns, a set-returning function in the condition.
MERGE INTO tgt t USING (VALUES (11)) AS v(id) ON t.id = v.id WHEN NOT MATCHED THEN INSERT VALUES (t.id, 1);
MERGE INTO tgt t USING (VALUES (11)) AS v(id) ON t.id = v.id WHEN NOT MATCHED BY SOURCE THEN UPDATE SET v = v.id;
MERGE INTO tgt t USING (VALUES (1)) AS v(id) ON t.id = v.id WHEN MATCHED THEN UPDATE SET id = 99 RETURNING *;
MERGE INTO tgt t USING (VALUES (1)) AS v(id) ON t.id = v.id WHEN MATCHED THEN UPDATE SET nope = 1;
MERGE INTO tgt t USING (VALUES (1)) AS v(id) ON t.id = v.id WHEN MATCHED AND generate_series(1, 2) > 0 THEN DELETE;
MERGE INTO tgt t USING (VALUES (1)) AS v(id) ON t.id = v.id WHEN MATCHED THEN INSERT VALUES (1, 1);
MERGE INTO tgt t USING (VALUES (1)) AS v(id) ON t.id = v.id WHEN NOT MATCHED THEN DELETE;

-- A source that is the target, a subquery over the target, a CTE.
BEGIN;
MERGE INTO tgt t USING tgt s2 ON s2.id = t.id + 1 WHEN MATCHED THEN UPDATE SET v = s2.v RETURNING t.id, t.v;
WITH src AS (SELECT id + 10 AS id, v FROM tgt) MERGE INTO tgt t USING src ON src.id = t.id
  WHEN NOT MATCHED THEN INSERT VALUES (src.id, src.v) RETURNING merge_action(), t.id;
SELECT count(*) FROM tgt;
ROLLBACK;

-- Unique violations from INSERT, CHECK from UPDATE; the statement undone as a whole.
CREATE TABLE mc (id int PRIMARY KEY, v int CHECK (v < 100));
INSERT INTO mc VALUES (1, 1);
MERGE INTO mc USING (VALUES (2, 2), (2, 3)) AS v(id, x) ON mc.id = v.id WHEN NOT MATCHED THEN INSERT VALUES (v.id, v.x);
MERGE INTO mc USING (VALUES (1, 500), (3, 3)) AS v(id, x) ON mc.id = v.id
  WHEN MATCHED THEN UPDATE SET v = v.x WHEN NOT MATCHED THEN INSERT VALUES (v.id, v.x);
SELECT * FROM mc ORDER BY id;

-- Triggers fired by MERGE: statement triggers of each action kind, row triggers.
CREATE TRIGGER mc_row BEFORE INSERT OR UPDATE OR DELETE ON mc FOR EACH ROW EXECUTE FUNCTION trg();
CREATE FUNCTION strg() RETURNS trigger LANGUAGE plpgsql AS $$
BEGIN INSERT INTO log VALUES (TG_OP || ' STATEMENT'); RETURN NULL; END $$;
CREATE TRIGGER mc_st AFTER INSERT OR UPDATE OR DELETE ON mc FOR EACH STATEMENT EXECUTE FUNCTION strg();
BEGIN;
MERGE INTO mc USING (VALUES (1, 5), (4, 4)) AS v(id, x) ON mc.id = v.id
  WHEN MATCHED THEN UPDATE SET v = v.x WHEN NOT MATCHED THEN INSERT VALUES (v.id, v.x);
SELECT what FROM log ORDER BY what;
ROLLBACK;
BEGIN;
MERGE INTO mc USING (VALUES (77)) AS v(id) ON mc.id = v.id WHEN MATCHED THEN DELETE;
SELECT what FROM log ORDER BY what;
ROLLBACK;

-- A BEFORE ROW trigger returning NULL skips the row; RETURNING omits it.
CREATE FUNCTION skip() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NULL; END $$;
CREATE TRIGGER mc_skip BEFORE UPDATE ON mc FOR EACH ROW EXECUTE FUNCTION skip();
MERGE INTO mc USING (VALUES (1, 9)) AS v(id, x) ON mc.id = v.id WHEN MATCHED THEN UPDATE SET v = v.x RETURNING merge_action(), mc.*;
DROP TRIGGER mc_skip ON mc;

--
-- Data-modifying WITH
--
CREATE TABLE w (id int PRIMARY KEY, v int);
INSERT INTO w SELECT g, g FROM generate_series(1, 5) g;

-- The main query sees the snapshot before the CTEs' writes.
BEGIN;
WITH d AS (DELETE FROM w WHERE id <= 2 RETURNING *) SELECT (SELECT count(*) FROM w) AS seen, (SELECT count(*) FROM d) AS deleted;
SELECT count(*) FROM w;
ROLLBACK;

-- Two CTEs changing one row: PostgreSQL's result is one change (undefined which); the
-- same row updated by two UPDATE CTEs.
BEGIN;
WITH a AS (UPDATE w SET v = 100 WHERE id = 1 RETURNING v), b AS (UPDATE w SET v = 200 WHERE id = 1 RETURNING v)
  SELECT (SELECT count(*) FROM a) + (SELECT count(*) FROM b) AS changed;
SELECT v IN (100, 200) FROM w WHERE id = 1;
ROLLBACK;

-- A CTE not referenced still runs; one referenced twice runs once.
BEGIN;
WITH a AS (DELETE FROM w WHERE id = 5 RETURNING id) SELECT 1;
SELECT count(*) FROM w;
WITH a AS (UPDATE w SET v = v + 1 RETURNING id) SELECT count(*) FROM a, a AS b;
SELECT sum(v) FROM w;
ROLLBACK;

-- RETURNING fed into another DML; INSERT ... SELECT from a DELETE (a move).
CREATE TABLE w2 (id int, v int);
BEGIN;
WITH moved AS (DELETE FROM w WHERE id % 2 = 0 RETURNING *) INSERT INTO w2 SELECT * FROM moved RETURNING *;
SELECT (SELECT count(*) FROM w), (SELECT count(*) FROM w2);
ROLLBACK;

-- DML CTEs in places they are not allowed.
SELECT * FROM (WITH d AS (DELETE FROM w RETURNING *) SELECT * FROM d) x;
WITH RECURSIVE r AS (DELETE FROM w RETURNING *) SELECT * FROM r;
CREATE VIEW wv AS WITH d AS (DELETE FROM w RETURNING *) SELECT * FROM d;
SELECT (WITH d AS (DELETE FROM w RETURNING id) SELECT count(*) FROM d);

-- A CTE's error aborts the statement: nothing of the others is kept.
BEGIN;
WITH a AS (DELETE FROM w WHERE id = 1 RETURNING *), b AS (INSERT INTO w VALUES (2, 2) RETURNING *) SELECT * FROM a, b;
ROLLBACK;
SELECT count(*) FROM w;

-- MERGE in WITH (PostgreSQL 17: MERGE ... RETURNING as a CTE).
BEGIN;
WITH m AS (MERGE INTO w USING (VALUES (1), (9)) AS v(id) ON w.id = v.id
  WHEN MATCHED THEN DELETE WHEN NOT MATCHED THEN INSERT VALUES (v.id, 0) RETURNING merge_action() AS a, w.id)
  SELECT a, id FROM m ORDER BY id;
ROLLBACK;

-- UPDATE ... FROM a data-modifying CTE.
BEGIN;
WITH d AS (DELETE FROM w2 RETURNING *), i AS (INSERT INTO w2 VALUES (1, 50) RETURNING *)
  UPDATE w SET v = i.v FROM i WHERE i.id = w.id RETURNING w.*;
ROLLBACK;

--
-- Found in H-R1, kept: the snapshot of the statement's reads (one per
-- statement, its CTEs' writes not seen), a FROM name shadowed in a subquery,
-- MERGE's RETURNING of the source with INSERT, '*' order.
--
CREATE TABLE w3 (id int PRIMARY KEY, v int);
INSERT INTO w3 SELECT g, g FROM generate_series(1, 4) g;
BEGIN;
WITH d AS (DELETE FROM w3 WHERE id = 1 RETURNING id) UPDATE w3 SET v = w3.v + x.v FROM w3 x WHERE x.id = 1 AND w3.id = 2 RETURNING w3.*;
WITH i AS (INSERT INTO w3 VALUES (9, 9) RETURNING id) SELECT count(*), (SELECT count(*) FROM i) FROM w3;
WITH u AS (UPDATE w3 SET v = 0 RETURNING id) INSERT INTO w3 SELECT id + 100, v FROM w3 RETURNING *;
-- One row deleted by two parts: one deletion (which one PostgreSQL leaves unspecified).
WITH a AS (DELETE FROM w3 WHERE id = 3 RETURNING id), b AS (DELETE FROM w3 WHERE id = 3 RETURNING id)
  SELECT (SELECT count(*) FROM a) + (SELECT count(*) FROM b) AS deleted;
WITH a AS (INSERT INTO w3 VALUES (50, 50) RETURNING id) UPDATE w3 SET v = -1 WHERE id = 50 RETURNING id;
SELECT * FROM w3 ORDER BY id;
ROLLBACK;
BEGIN;
UPDATE w3 SET v = (SELECT s.v FROM s WHERE s.id = 7) FROM s WHERE s.id = w3.id RETURNING w3.*;
UPDATE w3 SET v = (SELECT max(s.v) FROM s) + coalesce(s.v, 0) FROM s WHERE s.id = w3.id RETURNING w3.*;
UPDATE w3 SET v = 5 FROM s WHERE s.id = w3.id RETURNING (SELECT s.v FROM s WHERE s.id = 7);
ROLLBACK;
BEGIN;
MERGE INTO w3 USING (VALUES (1, 10), (77, 70)) AS q(id, x) ON w3.id = q.id
  WHEN MATCHED THEN UPDATE SET v = q.x WHEN NOT MATCHED THEN INSERT VALUES (q.id, q.x)
  RETURNING merge_action(), q.x, w3.*, q.*;
MERGE INTO w3 USING (VALUES (2), (78)) AS q(id) ON w3.id = q.id
  WHEN MATCHED THEN DELETE WHEN NOT MATCHED THEN INSERT DEFAULT VALUES RETURNING *;
ROLLBACK;
BEGIN;
UPDATE w3 SET v = row_number() OVER () RETURNING *;
UPDATE w3 SET v = sum(v) RETURNING *;
ROLLBACK;
MERGE INTO w3 USING (VALUES (1)) AS q(id) ON w3.id = q.id WHEN MATCHED AND count(*) > 0 THEN DELETE;
DROP TABLE w3;

-- Multiple-column SET.
CREATE TABLE mt (id int PRIMARY KEY, v int, note text);
INSERT INTO mt VALUES (1, 1, 'a'), (2, 2, 'b'), (3, 3, 'c');
CREATE TABLE ms (id int, v int);
INSERT INTO ms VALUES (1, 100), (2, 200), (2, 201);
BEGIN;
UPDATE mt SET (v, note) = (10, 'x') WHERE id = 1 RETURNING *;
UPDATE mt SET (v, note) = ROW(20, 'y') WHERE id = 2 RETURNING *;
UPDATE mt SET (note) = ('z') WHERE id = 3 RETURNING *;
UPDATE mt SET (note) = ROW('w') WHERE id = 3 RETURNING *;
UPDATE mt SET (v, note) = (SELECT ms.v, 'q' || ms.id FROM ms WHERE ms.id = mt.id AND ms.v = 100) WHERE id = 1 RETURNING *;
UPDATE mt SET (v, note) = (SELECT ms.v, 'none' FROM ms WHERE ms.id = 99) WHERE id = 3 RETURNING *;
UPDATE mt SET (v, note) = (DEFAULT, 'd') WHERE id = 3 RETURNING *;
UPDATE mt SET id = id + 10, (v, note) = (v * 2, note || '!') RETURNING *;
ROLLBACK;
UPDATE mt SET (v, note) = (SELECT ms.v, 'q' FROM ms WHERE ms.id = mt.id) WHERE id = 2;
UPDATE mt SET (v, note) = (1, 2, 3);
UPDATE mt SET (v, note) = (SELECT 1);
UPDATE mt SET (v, note) = (SELECT 1, 2, 3);
UPDATE mt SET (v, note) = (SELECT 'x', 2);
UPDATE mt SET (v, v) = (1, 2);
UPDATE mt SET (v, nope) = (1, 2);
UPDATE mt SET (v, note) = 1;
UPDATE mt SET (v, note) = (SELECT 1, 'a' UNION ALL SELECT 2, 'b');
BEGIN;
UPDATE mt SET (v, note) = (SELECT max(ms.v), count(*)::text FROM ms WHERE ms.id = mt.id) RETURNING *;
ROLLBACK;
INSERT INTO mt VALUES (1, 0, '') ON CONFLICT (id) DO UPDATE SET (v, note) = (excluded.v + 5, 'conf') RETURNING *;
MERGE INTO mt USING ms ON ms.id = mt.id AND ms.v = 100 WHEN MATCHED THEN UPDATE SET (v, note) = (ms.v, 'm') RETURNING mt.*;
DROP TABLE mt, ms;

-- References to FROM items that are not visible.
CREATE TABLE rt (id int, v int);
CREATE TABLE rs (id int, v int);
SELECT * FROM rt AS a WHERE rt.id = 1;
SELECT * FROM rt, (SELECT rt.v) l;
SELECT * FROM rs LEFT JOIN rs s3 ON s3.id = rt.id, rt;
SELECT * FROM rt a, rt WHERE rt.id = 1;
SELECT rt.* FROM rt AS a;
SELECT * FROM (SELECT * FROM rt AS a WHERE rt.id = 1) x;
UPDATE rt AS a SET v = 1 WHERE rt.id = 1;
UPDATE rt SET v = 0 FROM LATERAL (SELECT rt.v) l;
UPDATE rt SET v = 0 FROM rs JOIN rs s3 ON s3.id = rt.id;
DELETE FROM rt AS a USING rs WHERE rt.id = rs.id;
DELETE FROM rt USING rs JOIN rs s3 ON s3.id = rt.id;
INSERT INTO rt SELECT rt.id FROM rs;
DROP TABLE rt, rs;

DROP TABLE t, s, c, log, tgt, mc, w, w2;
DROP FUNCTION trg(), strg(), skip();
