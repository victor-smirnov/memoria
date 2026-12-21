-- V6 (docs/sql-testing-plan.md): ROLLUP, CUBE, GROUPING SETS, (), GROUPING().
CREATE TABLE g (a int, b text, c int);
INSERT INTO g VALUES (1, 'x', 10), (1, 'y', 20), (2, 'x', 30), (NULL, 'x', 5);
SELECT a, b, sum(c), grouping(a), grouping(a, b) FROM g GROUP BY ROLLUP (a, b) ORDER BY 1, 2, 4;
SELECT a, b, count(*), grouping(b, a) FROM g GROUP BY CUBE (a, b) ORDER BY 1, 2, 4;
SELECT a, b, sum(c) FROM g GROUP BY GROUPING SETS ((a), (b), ()) ORDER BY 1, 2, 3;
SELECT a, sum(c) FROM g GROUP BY a, ROLLUP (b) HAVING sum(c) > 10 ORDER BY 1, 2;
SELECT count(*) FROM g WHERE false GROUP BY ();
SELECT a + 1 AS x, sum(c) FROM g GROUP BY ROLLUP (a + 1) ORDER BY 1, 2;
SELECT a, b, sum(c) FROM g GROUP BY ROLLUP ((a, b)) ORDER BY 1, 2;
SELECT grouping(a) FROM g;
SELECT grouping(c) FROM g GROUP BY ROLLUP (a);
SELECT a FROM g WHERE grouping(a) = 0 GROUP BY a;
SELECT a, rank() OVER (ORDER BY sum(c)), sum(c) FROM g GROUP BY ROLLUP (a) ORDER BY 1;
SELECT a, b FROM g GROUP BY GROUPING SETS (a, ROLLUP (b), CUBE (a)) ORDER BY 1, 2;
SELECT rollup, cube, grouping, sets FROM (SELECT 1 AS rollup, 2 AS cube, 3 AS grouping, 4 AS sets) s;
