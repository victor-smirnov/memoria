-- V6 (docs/sql-testing-plan.md): PostgreSQL's operator precedences (gram.y): IS below
-- the comparisons, comparisons not associative, BETWEEN and LIKE not associative,
-- ANY and ALL at the other operators' level; the errors' positions.
SELECT 2 > ANY (ARRAY[1, 0]) BETWEEN true AND true;
SELECT 1 IS NOT NULL NOT IN (false);
SELECT -50 < ANY (ARRAY[-1, 3]) <> 1 IN (1e10::float8);
SELECT 1 IN (0) BETWEEN false AND false IS NOT NULL;
SELECT false BETWEEN true AND NOT (NULL IS NOT NULL);
SELECT 10 IS NOT NULL >= NOT (true);
SELECT true IS NOT DISTINCT FROM true IS NOT NULL;
SELECT 1 IS DISTINCT FROM 1 IS NOT NULL;
SELECT 1 < 2 < 3;
SELECT 1 IS NULL IS NULL, (1 IS DISTINCT FROM 2) IS NULL;
SELECT 7 < ANY (ARRAY[1]) >= false, 1 + 1 = ANY(ARRAY[2]), 'a' || 'b' = ANY(ARRAY['ab']);
SELECT 'a' NOT LIKE '%b' BETWEEN false AND true;
SELECT 'a' LIKE '_' NOT IN (SELECT 'a');
SELECT 1 <> 2 < ANY (ARRAY[100, 2]);
SELECT 1 = 10 = ANY (ARRAY[3]);
SELECT 100 > ANY (ARRAY[7]) > true < ANY (ARRAY[true]);
SELECT true BETWEEN 0 < ANY (ARRAY[1]) AND true;
SELECT true <> 1 > ANY (ARRAY[1]);
SELECT 1 > ANY (ARRAY[0]) >= false, 1 IS NULL = ANY (ARRAY[false]), NOT 1 = ANY(ARRAY[1]);
SELECT 1 IN (1) IS TRUE, 'a' LIKE 'a' = true, 2 BETWEEN 1 AND 3 = true;
SELECT 1 IS NOT DISTINCT FROM NOT EXISTS (SELECT 1);
SELECT true IS DISTINCT FROM NOT true;
SELECT 2 BETWEEN 1 AND 3 = ANY (ARRAY[true]);
SELECT 1 BETWEEN 1 < 2 AND 3 = ANY (ARRAY[7, 10]);
SELECT 2 BETWEEN 1 AND 2 || '' ;
SELECT 1 IS NULL = 1;
SELECT 1 < 2 = 3;
CREATE TABLE t (a text); INSERT INTO t VALUES ('ab');
SELECT a IN (SELECT 'ab'), (SELECT 'x') || a, 1 = (SELECT '1') FROM t;
SELECT a FROM t WHERE (a || a) NOT IN (SELECT 'b');
SELECT min(true);
SELECT max(a IS NULL) FROM t;
