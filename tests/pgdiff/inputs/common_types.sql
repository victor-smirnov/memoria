-- A list's common type (select_common_type) with oid and the reg types: UNION, VALUES,
-- CASE, COALESCE (found by COPY BINARY's bytes, docs/sql-copy-design.md C3).
SELECT pg_typeof(x) FROM (SELECT 7::oid AS x UNION ALL SELECT 0) s;
SELECT pg_typeof(x) FROM (SELECT 0 AS x UNION ALL SELECT 7::oid) s;
SELECT pg_typeof(x) FROM (SELECT 7::oid AS x UNION ALL SELECT 0::int8) s;
SELECT pg_typeof(x) FROM (VALUES (7::oid), (0)) v(x);
SELECT pg_typeof(CASE WHEN true THEN 7::oid ELSE 0 END);
SELECT pg_typeof(COALESCE(7::oid, 0));
SELECT pg_typeof(x) FROM (SELECT 1::int2 AS x UNION ALL SELECT 0) s;
SELECT pg_typeof(x) FROM (SELECT 1::regclass AS x UNION ALL SELECT 0::oid) s;
-- A whole-row reference in a USING or NATURAL join: all of the relation's columns.
CREATE TABLE wa(x int, y text);
CREATE TABLE wb(x int, y text, z int);
INSERT INTO wa VALUES (1, 'p'), (2, 'q');
INSERT INTO wb VALUES (1, 'p', 5), (3, 'r', 6);
SELECT wa::text, wb::text FROM wa JOIN wb USING (x);
SELECT wa, wb FROM wa NATURAL JOIN wb;
SELECT wa::text, wb::text FROM wa FULL JOIN wb USING (x) ORDER BY 1, 2;
SELECT wb.*, x FROM wa LEFT JOIN wb USING (x) ORDER BY x;
SELECT row_to_json(wb) FROM wa JOIN wb USING (x, y);
