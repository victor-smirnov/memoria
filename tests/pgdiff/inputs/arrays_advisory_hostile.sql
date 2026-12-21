-- Series 13 H-R8 (docs/pg-gaps-cluster-review.md): G12 multidimensional arrays, lower
-- bounds; G13 advisory locks (one session), EXPLAIN EXECUTE, CREATE TABLE AS EXECUTE.

-- input and output at the edges
SELECT '{}'::int[], '{{}}'::int[], '{{},{}}'::int[];
SELECT '{{1,2},{3,4}}'::int[], '[0:1][-1:0]={{1,2},{3,4}}'::int[];
SELECT '[-2147483648:-2147483647]={1,2}'::int[];
SELECT '[2147483646:2147483647]={1,2}'::int[];
SELECT '[1:2]={1}'::int[];
SELECT '[1:2][1:1]={{1},{2}}'::int[], '[1:2][1:1]={1,2}'::int[];
SELECT '{{1,2},{3}}'::int[];
SELECT '{{1,2},3}'::int[];
SELECT '{1,{2,3}}'::int[];
SELECT '{{{{{{{1}}}}}}}'::int[];
SELECT '{{{{{{1}}}}}}'::int[];
SELECT '[1:1]={}'::int[];
SELECT '[3:2]={}'::int[];
SELECT '{ {1 , 2} , {3,4} }'::int[];
SELECT '{"a b", "c\"d", NULL, "NULL", null, ""}'::text[];
SELECT '{a,b}'::text[] = '[1:2]={a,b}'::text[], '[0:1]={a,b}'::text[] = '{a,b}'::text[];
SELECT '{{1,2}}'::int[] = '{1,2}'::int[], '{{1,2}}'::int[] < '{1,2}'::int[], '{1,2}'::int[] < '{{1,2}}'::int[];
SELECT '[0:1]={1,2}'::int[] < '{1,2}'::int[], '{1,2}'::int[] < '[0:1]={1,2}'::int[];
SELECT ARRAY['{{1}}'::int[], '{{2}}'::int[]];
SELECT ARRAY[ARRAY[1,2], ARRAY[3]];
SELECT ARRAY[ARRAY[1,2], NULL];
SELECT ARRAY[ARRAY[]::int[], ARRAY[]::int[]];
SELECT ARRAY[[1,2],[3,4]]::text[], ARRAY[[1.5]]::int[];
SELECT array_dims('[0:1][-1:0]={{1,2},{3,4}}'::int[]), array_ndims('{{{1}}}'::int[]), array_dims('{}'::int[]);
SELECT array_lower('[5:6]={1,2}'::int[], 1), array_upper('[5:6]={1,2}'::int[], 1), array_lower('{1}'::int[], 2), array_length('{}'::int[], 1);
SELECT array_lower('{1}'::int[], 0), array_lower('{1}'::int[], -1), cardinality('{{1,2},{3,4}}'::int[]), cardinality('{}'::int[]);

-- subscripts
SELECT ('[0:1][-1:0]={{1,2},{3,4}}'::int[])[0][-1], ('[0:1][-1:0]={{1,2},{3,4}}'::int[])[1][0], ('[0:1][-1:0]={{1,2},{3,4}}'::int[])[1];
SELECT ('{{1,2},{3,4}}'::int[])[1:1], ('{{1,2},{3,4}}'::int[])[2][1:2], ('{{1,2},{3,4}}'::int[])[:][2:];
SELECT ('{{1,2},{3,4}}'::int[])[3:5], ('{{1,2},{3,4}}'::int[])[0:0], ('{1,2,3}'::int[])[2:1];
SELECT ('{1,2,3}'::int[])[NULL], ('{1,2,3}'::int[])[1:NULL], ('{1,2,3}'::int[])[-2147483648:2147483647];
SELECT ('{1,2,3}'::int[])[1][1][1][1][1][1][1];
SELECT ('{1,2,3}'::int[])['2'], ('{1,2,3}'::int[])[2.7], ('{1,2,3}'::int[])[2::bigint];
SELECT ('{1,2,3}'::int[])['x'];
SELECT ('{1,2,3}'::int[])[3000000000];
SELECT ('[-3:-1]={a,b,c}'::text[])[-3:-2], ('[-3:-1]={a,b,c}'::text[])[:-2];

-- assignment
CREATE TABLE a (id int PRIMARY KEY, v int[], t text[]);
INSERT INTO a VALUES (1, '{1,2,3}', '{}'), (2, '{{1,2},{3,4}}', NULL), (3, '[0:1]={5,6}', '{x}'), (4, NULL, NULL);
UPDATE a SET v[5] = 9 WHERE id = 1;
UPDATE a SET v[-1] = 0 WHERE id = 3;
UPDATE a SET v[3][1] = 9 WHERE id = 2;
UPDATE a SET v[2][2] = 40 WHERE id = 2;
UPDATE a SET v[1:2] = '{7,8}' WHERE id = 4;
UPDATE a SET t[3] = 'z' WHERE id = 1;
UPDATE a SET t[2] = 'y' WHERE id = 2;
SELECT id, v, t, array_dims(v), array_dims(t) FROM a ORDER BY id;
UPDATE a SET v[1:2] = '{1}' WHERE id = 1;
UPDATE a SET v[1:2] = '{1,2,3}' WHERE id = 1;
UPDATE a SET v[2:1] = '{}' WHERE id = 1;
UPDATE a SET v[1][1:2] = '{{5,6}}' WHERE id = 2;
UPDATE a SET v[1:2][1] = '{{5},{6}}' WHERE id = 2;
UPDATE a SET v[2147483647] = 1 WHERE id = 1;
UPDATE a SET v[-2147483648] = 1 WHERE id = 1;
UPDATE a SET v[NULL] = 1 WHERE id = 1;
UPDATE a SET v[1] = NULL WHERE id = 1;
UPDATE a SET v[1] = 'x' WHERE id = 1;
UPDATE a SET v[1:1] = 7 WHERE id = 1;
SELECT id, v FROM a ORDER BY id;
INSERT INTO a (id, v[2], t[0:1]) VALUES (5, 5, '{p,q}');
INSERT INTO a (id, v[1], v[2]) VALUES (6, 1, 2);
INSERT INTO a (id, v[1][2]) VALUES (7, 1);
SELECT id, v, t, array_dims(v), array_dims(t) FROM a WHERE id > 4 ORDER BY id;

-- operators and functions over shapes
SELECT '{{1,2}}'::int[] || '{{3,4}}'::int[], '{{1,2}}'::int[] || '{3,4}'::int[], '{3,4}'::int[] || '{{1,2}}'::int[];
SELECT '{{1,2}}'::int[] || '{3}'::int[];
SELECT '{{{1}}}'::int[] || '{1}'::int[];
SELECT '[0:0]={1}'::int[] || '[5:5]={2}'::int[], '[0:0][3:3]={{1}}'::int[] || '{{2}}'::int[];
SELECT '{}'::int[] || '{{1}}'::int[], '{{1}}'::int[] || '{}'::int[], '{}'::int[] || 1, 1 || '{}'::int[];
SELECT array_append('{{1}}'::int[], 2);
SELECT array_prepend(2, '{{1}}'::int[]);
SELECT array_append('[3:4]={1,2}'::int[], 3), array_prepend(0, '[3:4]={1,2}'::int[]);
SELECT array_cat(NULL::int[], '{{1}}'), array_cat('{{1}}', NULL::int[]);
SELECT array_position('{{1,2}}'::int[], 1);
SELECT array_positions('{{1,2}}'::int[], 1);
SELECT array_remove('{{1,2}}'::int[], 1);
SELECT array_remove('[0:2]={1,2,1}'::int[], 1), array_replace('{{1,2},{1,3}}'::int[], 1, 9), array_position('[-1:1]={a,b,c}'::text[], 'b');
SELECT array_to_string('{{1,NULL},{3,4}}'::int[], ',', '*'), array_to_string('[0:1]={a,b}'::text[], '-');
SELECT unnest('[0:1][2:3]={{1,2},{3,4}}'::int[]);
SELECT * FROM unnest('{{1,2},{3,4}}'::int[], '{a,b,c}'::text[]);
SELECT generate_subscripts('[-1:1]={a,b,c}'::text[], 1), generate_subscripts('{{1,2},{3,4}}'::int[], 2, true);
SELECT generate_subscripts('{1}'::int[], 3), generate_subscripts('{}'::int[], 1);
SELECT trim_array('{{1,2},{3,4},{5,6}}'::int[], 1), trim_array('[0:2]={1,2,3}'::int[], 2);
SELECT trim_array('{1,2}'::int[], 3);
SELECT trim_array('{1,2}'::int[], -1);
SELECT array_reverse('{{1,2},{3,4}}'::int[]), array_reverse('[5:7]={a,b,c}'::text[]);
SELECT array_sort('{{3,4},{1,2}}'::int[]), array_sort('[2:4]={c,a,b}'::text[]);
SELECT array_fill(7, '{2,2}'), array_fill(7, '{2}', '{-1}'), array_fill('x'::text, '{0}');
SELECT array_fill(7, '{2,2}', '{1}');
SELECT array_fill(7, '{-1}');
SELECT array_fill(7, NULL);
SELECT array_fill(7, '{1,1,1,1,1,1,1}');
SELECT array_fill(7, '{{1}}');
SELECT '{{1,2},{3,4}}'::int[] @> '{4}', '{4,4}'::int[] <@ '{{4}}', '{{1,2}}'::int[] && '[7:7]={2}';
SELECT 3 = ANY ('{{1,2},{3,4}}'::int[]), 5 > ALL ('{{1,2},{3,4}}'::int[]);
SELECT array_agg(v) FROM (VALUES ('{1,2}'::int[]), ('{3,4}')) s(v);
SELECT array_agg(v) FROM (VALUES ('[0:1]={1,2}'::int[]), ('{3,4}')) s(v);
SELECT array_agg(v) FROM (VALUES ('{1,2}'::int[]), ('{3}')) s(v);
SELECT array_agg(v) FROM (VALUES ('{1,2}'::int[]), (NULL)) s(v);
SELECT array_agg(v) FROM (VALUES ('{}'::int[])) s(v);
SELECT array_agg(v ORDER BY v DESC) FROM (VALUES ('{{1}}'::int[]), ('{{2}}')) s(v);
SELECT ARRAY(SELECT '{1,2}'::int[] FROM generate_series(1, 2));
SELECT ARRAY(SELECT '{}'::int[]);
SELECT to_json('[0:1][1:2]={{1,2},{3,4}}'::int[]), to_jsonb('{{"a"},{NULL}}'::text[]), row_to_json(row('{{1}}'::int[]));
SELECT array_to_json('{{1,2},{3,4}}'::int[], true);
SELECT '{{1,2},{3,4}}'::int[]::text, '[0:1]={1,2}'::int[]::text::int[], '{{1,2}}'::int[]::bigint[], '{{1.6}}'::numeric[]::int[];
SELECT string_to_array('1,2', ',')::int[], ('{1,2}'::int[])::text[];
SELECT pg_typeof('{{1}}'::int[]), format_type('int4[]'::regtype, NULL), '{{1}}'::int[][]::text;
SELECT ARRAY[1,2] IS DISTINCT FROM '[0:1]={1,2}', ARRAY[1,2] IS NOT DISTINCT FROM '{1,2}';
SELECT DISTINCT v FROM (VALUES ('{1,2}'::int[]), ('[0:1]={1,2}'), ('{1,2}'), ('{{1,2}}')) s(v) ORDER BY v;
SELECT v, count(*) FROM (VALUES ('{1,2}'::int[]), ('[0:1]={1,2}'), ('{1,2}')) s(v) GROUP BY v ORDER BY v;
SELECT max(v), min(v) FROM (VALUES ('{1,2}'::int[]), ('[0:1]={1,2}'), ('{{1,2}}')) s(v);
CREATE TABLE ak (k int[] PRIMARY KEY);
INSERT INTO ak VALUES ('{1,2}'), ('[0:1]={1,2}'), ('{{1,2}}');
INSERT INTO ak VALUES ('[1:2]={1,2}');
SELECT k, array_dims(k) FROM ak ORDER BY k;
SELECT k FROM ak WHERE k = '[0:1]={1,2}';
COPY ak TO STDOUT;
COPY ak TO STDOUT (FORMAT csv);
DROP TABLE ak;

-- PL/pgSQL over shapes
DO $$
DECLARE a int[] := '[0:1][0:1]={{1,2},{3,4}}'; x int; s int[];
BEGIN
  FOREACH x IN ARRAY a LOOP RAISE NOTICE 'x %', x; END LOOP;
  FOREACH s SLICE 1 IN ARRAY a LOOP RAISE NOTICE 's % %', s, array_dims(s); END LOOP;
  FOREACH s SLICE 2 IN ARRAY a LOOP RAISE NOTICE 's2 % %', s, array_dims(s); END LOOP;
  a[0][0] := 10;
  a[1:1][0:1] := '{{30,40}}';
  RAISE NOTICE 'a % %', a, array_dims(a);
END $$;
DO $$
DECLARE a int[] := '{{1,2}}'; s int[];
BEGIN
  FOREACH s SLICE 3 IN ARRAY a LOOP END LOOP;
END $$;
DO $$
DECLARE a int[] := '{{1,2}}'; s int;
BEGIN
  FOREACH s SLICE 1 IN ARRAY a LOOP END LOOP;
END $$;
DO $$
DECLARE a int[] := '{{1,2}}';
BEGIN
  a[3][1] := 5;
END $$;
DO $$
DECLARE a int[];
BEGIN
  a[-5] := 1; a[-3] := 3;
  RAISE NOTICE '% %', a, array_dims(a);
END $$;

-- advisory locks: one session's counts, transactions, savepoints, warnings
SELECT pg_advisory_lock(1), pg_advisory_lock(1), pg_advisory_lock_shared(1);
SELECT mode, granted, objid FROM pg_locks WHERE locktype = 'advisory' ORDER BY mode;
SELECT pg_advisory_unlock(1), pg_advisory_unlock(1), pg_advisory_unlock(1);
SELECT pg_advisory_unlock_shared(1), pg_advisory_unlock_shared(1);
SELECT count(*) FROM pg_locks WHERE locktype = 'advisory';
SELECT pg_advisory_lock(-1), pg_advisory_lock(9223372036854775807), pg_advisory_lock(-9223372036854775808), pg_advisory_lock(-2147483648, 2147483647);
SELECT classid, objid, objsubid FROM pg_locks WHERE locktype = 'advisory' ORDER BY 1, 2, 3;
SELECT pg_advisory_unlock_all();
SELECT pg_advisory_lock(NULL);
SELECT pg_advisory_lock(1, NULL);
SELECT pg_try_advisory_lock(NULL::bigint) IS NULL;
SELECT pg_advisory_lock(1.5);
SELECT pg_advisory_lock('7');
SELECT pg_advisory_lock(2147483648::bigint, 1);
SELECT pg_advisory_xact_lock(5);
BEGIN;
SELECT pg_advisory_xact_lock(5), pg_advisory_lock(6), pg_try_advisory_xact_lock_shared(7);
SAVEPOINT s1;
SELECT pg_advisory_xact_lock(8), pg_advisory_lock(9);
SELECT objid, mode FROM pg_locks WHERE locktype = 'advisory' ORDER BY objid, mode;
ROLLBACK TO s1;
SELECT objid, mode FROM pg_locks WHERE locktype = 'advisory' ORDER BY objid, mode;
SELECT pg_advisory_unlock(5);
COMMIT;
SELECT objid, mode FROM pg_locks WHERE locktype = 'advisory' ORDER BY objid, mode;
BEGIN;
SELECT pg_advisory_lock(10);
ROLLBACK;
SELECT objid, mode FROM pg_locks WHERE locktype = 'advisory' ORDER BY objid, mode;
SELECT pg_advisory_unlock_all();
BEGIN;
SELECT pg_advisory_xact_lock(11);
SELECT 1/0;
SELECT pg_advisory_xact_lock(12);
ROLLBACK;
SELECT count(*) FROM pg_locks WHERE locktype = 'advisory';
SELECT pg_try_advisory_lock(20), pg_try_advisory_lock_shared(20), pg_try_advisory_xact_lock(20);
SELECT pg_advisory_unlock(20), pg_advisory_unlock_shared(20), pg_advisory_unlock(20);
SELECT locktype, database = (SELECT oid FROM pg_database WHERE datname = current_database()), virtualtransaction IS NOT NULL, pid = pg_backend_pid(), fastpath FROM pg_locks WHERE locktype = 'advisory';
SELECT pg_advisory_unlock_all();
CREATE FUNCTION lk(k bigint) RETURNS boolean LANGUAGE plpgsql AS $$
BEGIN
  PERFORM pg_advisory_xact_lock(k);
  BEGIN
    PERFORM pg_advisory_xact_lock(k + 1);
    RAISE EXCEPTION 'boom';
  EXCEPTION WHEN raise_exception THEN
    NULL;
  END;
  RETURN true;
END $$;
BEGIN;
SELECT lk(30);
SELECT objid FROM pg_locks WHERE locktype = 'advisory' ORDER BY objid;
COMMIT;
SELECT count(*) FROM pg_locks WHERE locktype = 'advisory';
DROP FUNCTION lk;
SET lock_timeout = '10ms';
SELECT pg_advisory_lock(40), pg_advisory_lock(40);
SELECT pg_advisory_unlock_all();
RESET lock_timeout;
SHOW deadlock_timeout;
SET deadlock_timeout = 0;
SET deadlock_timeout = '2s';
SHOW deadlock_timeout;
RESET deadlock_timeout;

-- EXPLAIN EXECUTE, CREATE TABLE AS EXECUTE
CREATE TABLE src (a int, b text);
INSERT INTO src VALUES (1, 'x'), (2, 'y'), (3, NULL);
PREPARE q(int) AS SELECT a, b FROM src WHERE a >= $1 ORDER BY a;
PREPARE ins(int, text) AS INSERT INTO src VALUES ($1, $2) RETURNING *;
CREATE TABLE c1 AS EXECUTE q(2);
SELECT * FROM c1 ORDER BY a;
CREATE TABLE c2 (x, y) AS EXECUTE q(1);
SELECT * FROM c2 ORDER BY x;
CREATE TABLE c3 (x, y, z) AS EXECUTE q(1);
CREATE TABLE c4 (x) AS EXECUTE q(1);
SELECT * FROM c4 ORDER BY x;
CREATE TABLE c5 AS EXECUTE q(1) WITH NO DATA;
SELECT count(*) FROM c5;
CREATE TABLE IF NOT EXISTS c1 AS EXECUTE q(1);
CREATE TABLE c6 AS EXECUTE q;
CREATE TABLE c6 AS EXECUTE q(1, 2);
CREATE TABLE c6 AS EXECUTE q('x');
CREATE TABLE c6 AS EXECUTE nosuch(1);
CREATE TABLE c6 AS EXECUTE ins(9, 'n');
CREATE TEMP TABLE c7 AS EXECUTE q(3);
SELECT * FROM c7;
CREATE UNLOGGED TABLE c8 AS EXECUTE q(3);
SELECT relpersistence FROM pg_class WHERE relname = 'c8';
SELECT * FROM c8;
CREATE MATERIALIZED VIEW c9 AS EXECUTE q(1);
EXPLAIN (COSTS OFF) EXECUTE nosuch(1);
EXPLAIN (COSTS OFF) EXECUTE q;
EXPLAIN (COSTS OFF) EXECUTE q('x');
EXPLAIN ANALYZE EXECUTE ins(10, 'm');
SELECT count(*) FROM src WHERE a = 10;
EXPLAIN (FORMAT json, COSTS OFF) EXECUTE nosuch(1);
PREPARE dd AS CREATE TABLE zz (a int);
PREPARE cc AS EXECUTE q(1);
PREPARE ex AS EXPLAIN SELECT 1;
DEALLOCATE q;
CREATE TABLE c10 AS EXECUTE q(1);
EXECUTE q(1);
DEALLOCATE ALL;
EXECUTE ins(1, 'a');
SELECT name, statement, parameter_types, from_sql FROM pg_prepared_statements;
PREPARE r(int[]) AS SELECT $1[2], array_dims($1);
EXECUTE r('[0:2]={1,2,3}');
EXECUTE r(ARRAY[[1,2],[3,4]]);
CREATE TABLE c11 AS EXECUTE r('{{1,2},{3,4}}');
SELECT * FROM c11;
DEALLOCATE r;
-- H-R8 after the fixes: a temporary CREATE TABLE AS EXECUTE's table after a failing statement
PREPARE q2(int) AS SELECT a, b FROM src WHERE a >= $1 AND a < 10 ORDER BY a;
CREATE TEMP TABLE c12 AS EXECUTE q2(1);
SELEC 1;
SELECT count(*) FROM c12;
SELECT 1/0;
SELECT count(*) FROM c12;
BEGIN;
CREATE TABLE c13 AS EXECUTE q2(2);
SELECT count(*) FROM c13;
ROLLBACK;
SELECT count(*) FROM c13;
DEALLOCATE q2;
CREATE UNLOGGED TABLE ul (a int PRIMARY KEY, b text);
INSERT INTO ul VALUES (1, 'x');
SELECT relpersistence FROM pg_class WHERE relname = 'ul';
CREATE UNLOGGED TEMP TABLE ul2 (a int);
CREATE TEMP UNLOGGED TABLE ul2 (a int);
CREATE UNLOGGED TABLE ul3 AS SELECT 1 AS a;
SELECT relpersistence, (SELECT count(*) FROM ul3) FROM pg_class WHERE relname = 'ul3';
CREATE UNLOGGED VIEW ulv AS SELECT 1;
SELECT * FROM unnest('{1,2}'::int[], '{a,b,c}'::text[], '{{1.5}}'::numeric[]) AS u(x, y, z);
SELECT * FROM unnest('{}'::int[], '{}'::text[]);
SELECT * FROM unnest('{1}'::int[], NULL::text[]);
SELECT * FROM unnest(ARRAY[1,2], ARRAY['a']) WITH ORDINALITY;
SELECT x FROM unnest('{1}'::int[], '{2}'::int[]) AS u(x, x);
DROP TABLE a, src, c1, c2, c4, c5, c7, c8, c11, c12, ul, ul3;
