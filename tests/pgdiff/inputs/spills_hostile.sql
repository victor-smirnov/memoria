-- Series 10, T-R6 (docs/session-store-review.md): the external algorithms at 64kB on hostile
-- data: equal keys, skew, NULLs, values equal in different forms, values longer than a piece.
SET work_mem = '64kB';
CREATE TABLE eq AS SELECT 1 AS k, g AS v, md5(g::text) AS m FROM generate_series(1, 40000) g;
CREATE TABLE sk AS SELECT CASE WHEN g % 10 = 0 THEN g ELSE 7 END AS k, g AS v FROM generate_series(1, 40000) g;
CREATE TABLE nu AS SELECT CASE WHEN g % 3 = 0 THEN NULL ELSE g % 5000 END AS k, CASE WHEN g % 4 = 0 THEN NULL ELSE md5(g::text) END AS m FROM generate_series(1, 30000) g;
CREATE TABLE big AS SELECT g AS k, repeat(md5(g::text), 40 + g % 200) AS b FROM generate_series(1, 400) g;
-- equal keys
SELECT count(*), sum(v), min(m), max(m) FROM (SELECT * FROM eq ORDER BY k OFFSET 0) x;
SELECT k, count(*), sum(v) FROM eq GROUP BY k;
SELECT count(DISTINCT k), count(DISTINCT m) FROM eq;
SELECT count(*) FROM (SELECT DISTINCT k FROM eq) x;
SELECT count(*) FROM (SELECT k FROM eq INTERSECT ALL SELECT k FROM eq) x;
SELECT count(*) FROM (SELECT k FROM eq EXCEPT ALL SELECT k FROM eq WHERE v % 2 = 0) x;
SELECT sum(rn), max(rn) FROM (SELECT row_number() OVER (PARTITION BY k ORDER BY v) AS rn FROM eq) x;
SELECT sum(r) FROM (SELECT rank() OVER (ORDER BY k) AS r FROM eq) x;
-- skew in a hash join: one key on most rows of both sides
SELECT count(*) FROM sk a JOIN sk b ON a.k = b.k WHERE a.v < 3000;
SELECT count(*), sum(a.v) FROM sk a JOIN eq b ON a.k = b.k - 1 + 7;
SELECT count(*) FROM sk a LEFT JOIN sk b ON a.k = b.k AND b.v < 50 WHERE a.v % 100 = 0;
SELECT count(*) FROM sk a FULL JOIN (SELECT k FROM sk WHERE v < 20) b ON a.k = b.k;
-- NULLs
SELECT count(*), count(k), count(m) FROM (SELECT * FROM nu ORDER BY k NULLS FIRST, m DESC NULLS LAST OFFSET 0) x;
SELECT k IS NULL, count(*), count(m) FROM nu GROUP BY k IS NULL ORDER BY 1;
SELECT count(*) FROM (SELECT DISTINCT k, m FROM nu) x;
SELECT count(*) FROM nu a JOIN nu b ON a.k = b.k WHERE a.m < '1';
SELECT count(*) FROM (SELECT k FROM nu INTERSECT SELECT k FROM nu WHERE m IS NULL) x;
SELECT count(*) FROM (SELECT k, m FROM nu EXCEPT SELECT k, m FROM nu WHERE k > 100) x;
SELECT count(*) FROM nu WHERE k NOT IN (SELECT k FROM nu WHERE m IS NULL);
SELECT count(*) FROM nu WHERE k NOT IN (SELECT k FROM nu WHERE k IS NOT NULL AND m < '8');
SELECT count(*) FROM nu WHERE k IN (SELECT k FROM nu WHERE m < '8');
SELECT count(*) FROM nu WHERE (k, m) IN (SELECT k, m FROM nu WHERE m < '4');
SELECT string_agg(DISTINCT m, ',' ORDER BY m) IS NULL, count(DISTINCT m) FROM nu WHERE k < 3;
-- values equal in different forms
CREATE TABLE fl AS SELECT CASE g % 6 WHEN 0 THEN 0.0::float8 WHEN 1 THEN -0.0::float8 WHEN 2 THEN 'NaN'::float8 WHEN 3 THEN 'Infinity'::float8 WHEN 4 THEN g::float8 ELSE '-Infinity'::float8 END AS f,
  CASE g % 5 WHEN 0 THEN 1.0 WHEN 1 THEN 1.00 WHEN 2 THEN 'NaN'::numeric WHEN 3 THEN -0.000 ELSE (g % 100)::numeric / 4 END AS n,
  CASE g % 3 WHEN 0 THEN 'a'::char(4) WHEN 1 THEN 'a  '::char(4) ELSE ('x' || g % 50)::char(4) END AS c FROM generate_series(1, 30000) g;
SELECT f::text, count(*) FROM fl GROUP BY f ORDER BY f LIMIT 8;
SELECT n::text, count(*) FROM fl GROUP BY n ORDER BY n LIMIT 8;
SELECT c, count(*) FROM fl GROUP BY c ORDER BY c LIMIT 5;
SELECT count(*) FROM (SELECT DISTINCT f FROM fl) x;
SELECT count(*) FROM (SELECT DISTINCT n FROM fl) x;
SELECT count(*) FROM (SELECT DISTINCT c FROM fl) x;
SELECT count(*) FROM fl a JOIN (SELECT DISTINCT f FROM fl) b ON a.f = b.f;
SELECT count(*) FROM fl WHERE n IN (SELECT n FROM fl WHERE n = 1);
SELECT count(*) FROM fl WHERE f IN (SELECT 0.0::float8 UNION SELECT 'NaN'::float8);
SELECT count(*) FROM fl WHERE c IN (SELECT 'a'::char(4));
SELECT count(*) FROM (SELECT f FROM fl INTERSECT ALL SELECT f FROM fl WHERE f = 0) x;
SELECT count(*) FROM (SELECT n FROM fl EXCEPT SELECT n FROM fl WHERE n <> 1) x;
-- values larger than a spill's piece
SELECT count(*), sum(length(b)) FROM (SELECT * FROM big ORDER BY b OFFSET 0) x;
SELECT count(*) FROM (SELECT DISTINCT b FROM big) x;
SELECT count(*) FROM big a JOIN big b ON a.b = b.b;
SELECT count(*) FROM big WHERE b IN (SELECT b FROM big WHERE k % 2 = 0);
SELECT count(*) FROM big WHERE b NOT IN (SELECT b FROM big WHERE k % 3 = 0);
SELECT count(*) FROM (SELECT b FROM big UNION SELECT b FROM big WHERE k < 100) x;
SELECT sum(length(lb)) FROM (SELECT lag(b) OVER (ORDER BY k DESC) AS lb FROM big) x;
SELECT length(string_agg(b, '' ORDER BY b DESC)) FROM big;
SELECT count(*) FROM big a WHERE EXISTS (SELECT 1 FROM big b WHERE b.b = a.b AND b.k <> a.k);
