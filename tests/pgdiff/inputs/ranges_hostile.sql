-- Series 13 H-R9 (docs/pg-gaps-cluster-review.md): G14 ranges and multiranges as an
-- attacker: canonical forms at the types' edges, input syntax, empty and infinite
-- bounds, keys, operators, aggregates, user ranges.

-- canonical forms at the edges
SELECT int4range(2147483646, 2147483647, '[]');
SELECT int4range(2147483647, NULL, '[)');
SELECT int4range(2147483647, 2147483647, '[]');
SELECT int4range(-2147483648, -2147483648, '(]');
SELECT int4range(-2147483648, -2147483647, '()');
SELECT int8range(9223372036854775807, NULL, '(]');
SELECT int8range(9223372036854775806, 9223372036854775807, '(]');
SELECT int8range(9223372036854775806, 9223372036854775807, '[]');
SELECT daterange('infinity', NULL, '[]'), daterange('-infinity', 'infinity', '[]'), daterange(NULL, 'infinity', '(]');
SELECT daterange('5874897-12-31', NULL, '[]');
SELECT daterange('5874897-12-31', '5874897-12-31', '[]');
SELECT daterange('4714-11-24 BC', '4714-11-24 BC', '[]');
SELECT int4range(3, 3, '[)'), int4range(3, 3, '[]'), int4range(3, 3, '(]'), int4range(4, 3);
SELECT int4range(NULL, NULL), int4range(NULL, NULL, '[]'), numrange(NULL, 1, '[)');
SELECT numrange(1, 'NaN'), numrange('NaN', 'NaN', '[]');
SELECT numrange(1.0, 1.00, '[]'), numrange(1.0, 1.00, '[)');
SELECT tsrange('infinity', 'infinity', '[]'), tsrange('infinity', 'infinity', '[)'), tsrange('-infinity', 'infinity');
SELECT int4range(1, 2, 'x');
SELECT int4range(1, 2, NULL);
SELECT int4range(1, 2, '[');
SELECT int4range(1.5, 2.5);
SELECT int4range('1', '2');

-- input syntax
SELECT ' [ 1 , 5 ) '::int4range, '[1,5)'::int4range = '[1,4]'::int4range, '(0,5)'::int4range;
SELECT '[,]'::int4range, '(,)'::int4range, '[,5]'::int4range, 'empty'::int4range, ' EMPTY '::int4range;
SELECT '["",""]'::textrange;
SELECT '["a","b"]'::tstzrange;
SELECT '[a\,b,c]'::text::textrange;
SELECT '[1,5'::int4range;
SELECT '[1,5)x'::int4range;
SELECT '[1;5)'::int4range;
SELECT '[5,1]'::int4range;
SELECT '[1,2,3]'::int4range;
SELECT 'emptyx'::int4range;
SELECT '[ "1" , "5" )'::int4range, '[1,"5")'::int4range;
SELECT '[1,5)'::int4range::text, '(1,5]'::int4range::text, '[1.5,5)'::numrange::text;
SELECT '[1, 2147483648)'::int4range;
SELECT '[2024-02-30, 2024-03-01)'::daterange;
SELECT '{[1,2), [3,4)}'::int4multirange, '{}'::int4multirange, ' { } '::int4multirange;
SELECT '{[1,3), [2,5), empty, [7,7], (10,11)}'::int4multirange;
SELECT '{[1,2),}'::int4multirange;
SELECT '{[1,2) [3,4)}'::int4multirange;
SELECT '{[1,2)'::int4multirange;
SELECT '{[1,2)} x'::int4multirange;
SELECT '[1,2)'::int4multirange;
SELECT '{[3,4), [1,2)}'::int4multirange = '{[1,2),[3,4)}'::int4multirange;
SELECT '{(,5), [3,)}'::int4multirange, '{(,)}'::int4multirange;

-- operators and their edge cases
SELECT 'empty'::int4range @> 1, 'empty'::int4range <@ int4range(1,2), int4range(1,2) @> 'empty'::int4range, 'empty'::int4range && 'empty';
SELECT 'empty'::int4range << int4range(1,2), int4range(1,2) -|- 'empty', 'empty'::int4range &< int4range(1,2);
SELECT int4range(1,5) - int4range(2,3);
SELECT int4range(1,5) - int4range(5,6), int4range(1,5) - int4range(0,10), int4range(1,5) - 'empty';
SELECT int4range(1,5) + int4range(5,9), int4range(1,5) + int4range(6,9);
SELECT int4range(1,5) + 'empty', 'empty'::int4range + 'empty';
SELECT int4range(1,5) * int4range(3,9), int4range(1,5) * int4range(6,9), int4range(NULL, 5) * int4range(3, NULL);
SELECT range_merge(int4range(1,2), int4range(5,6)), range_merge('empty'::int4range, int4range(1,2)), range_merge('empty'::int4range, 'empty');
SELECT int4range(1,5) -|- int4range(5,7), int4range(1,5,'[]') -|- int4range(5,7,'(]'), numrange(1,5,'[]') -|- numrange(5,7,'(]'), numrange(1,5) -|- numrange(5,7);
SELECT int4range(1,5) < int4range(1,6), 'empty'::int4range < int4range(-2147483648, -2147483647), int4range(NULL,1) < int4range(-2147483648, 1);
SELECT int4range(NULL, 1) = int4range(NULL, 1, '[)'), int4range(NULL, 1) = '(,1)'::int4range;
SELECT lower('empty'::int4range), upper(int4range(1,NULL)), lower_inc('[,5)'::int4range), upper_inf(int4range(1,NULL)), isempty('empty'::int4range), lower_inf('empty'::int4range);
SELECT lower(int4range(1, 5, '(]')), upper(int4range(1, 5, '(]')), upper_inc(int4range(1, 5, '(]'));
SELECT 5 <@ int4range(1, NULL), NULL::int <@ int4range(1, 5), int4range(1, 5) @> NULL::int;
SELECT numrange(1,5) @> 2.5, numrange(1,5) @> 5, numrange(1,5,'[]') @> 5, daterange('2024-01-01', NULL) @> 'infinity'::date;
SELECT int4range(1,5) @> 3::bigint;
SELECT int4range(1,5) @> 3.5;
SELECT int4range(1,5) = numrange(1,5);
SELECT int4range(1,5) && int8range(1,5);

-- multiranges
SELECT '{[1,3), [5,8)}'::int4multirange - '{[2,6)}'::int4multirange, '{[1,3), [5,8)}'::int4multirange * '{[2,6)}', '{[1,3)}'::int4multirange + '{[3,5)}';
SELECT '{[1,3), [5,8)}'::int4multirange @> 6, '{[1,3), [5,8)}'::int4multirange @> int4range(2,7), '{[1,3), [5,8)}'::int4multirange @> '{}'::int4multirange;
SELECT '{}'::int4multirange @> 'empty'::int4range, 'empty'::int4range <@ '{}'::int4multirange, '{}'::int4multirange && '{}'::int4multirange;
SELECT range_merge('{[1,3), [5,8)}'::int4multirange), range_merge('{}'::int4multirange), multirange(int4range(1,2)), multirange('empty'::int4range);
SELECT int4multirange(), int4multirange(int4range(5,6), int4range(1,2), NULL);
SELECT int4multirange(int4range(1,2), 'empty', int4range(2,3));
SELECT lower('{}'::int4multirange), upper('{[1,3), [5,)}'::int4multirange), isempty('{}'::int4multirange), lower_inf('{(,3)}'::int4multirange);
SELECT unnest('{[5,8), [1,3)}'::int4multirange), unnest('{}'::int4multirange);
SELECT '{[1,3), [5,8)}'::int4multirange < '{[1,3), [5,9)}', '{}'::int4multirange < '{[1,2)}', '{[1,2)}'::int4multirange < '{[1,2), [3,4)}';
SELECT '{[1,3)}'::int4multirange = int4range(1,3)::int4multirange, int4range(1,3)::int4multirange;
SELECT '{[1,3), [5,8)}'::int4multirange::text::int4multirange, '{[1.5,2)}'::nummultirange;
SELECT '{[1,3), [5,8)}'::int4multirange -|- int4range(3,5), '{[1,3)}'::int4multirange << '{[5,8)}', '{[1,3)}'::int4multirange &> '{[0,2)}';

-- aggregates
SELECT range_agg(r) FROM (VALUES (int4range(1,3)), (int4range(2,5)), ('empty'), (NULL), (int4range(7,8))) s(r);
SELECT range_agg(r) FROM (VALUES (NULL::int4range)) s(r);
SELECT range_agg(r) FROM (VALUES ('empty'::int4range)) s(r);
SELECT range_intersect_agg(r) FROM (VALUES (int4range(1,10)), (int4range(3,6)), (NULL), (int4range(5,20))) s(r);
SELECT range_intersect_agg(r) FROM (VALUES (int4range(1,3)), (int4range(5,6))) s(r);
SELECT range_intersect_agg(r) FROM (VALUES (NULL::int4range)) s(r);
SELECT range_agg(m) FROM (VALUES ('{[1,2), [5,6)}'::int4multirange), ('{[2,3)}'), ('{}')) s(m);
SELECT range_intersect_agg(m) FROM (VALUES ('{[1,4), [5,9)}'::int4multirange), ('{[2,6)}')) s(m);
SELECT k, range_agg(r ORDER BY r) FROM (VALUES (1, int4range(1,2)), (1, int4range(2,3)), (2, int4range(5,6))) s(k, r) GROUP BY k ORDER BY k;
SELECT range_agg(r) OVER (ORDER BY lower(r)) FROM (VALUES (int4range(1,2)), (int4range(3,4)), (int4range(2,3))) s(r);
SELECT min(r), max(r) FROM (VALUES (int4range(1,3)), ('empty'), (int4range(NULL,2)), (int4range(1,NULL))) s(r);

-- keys, DISTINCT, GROUP BY, ORDER BY over equal ranges written differently
CREATE TABLE rk (r int4range PRIMARY KEY, m int4multirange UNIQUE, d daterange);
INSERT INTO rk VALUES ('[1,3)', '{[1,2)}', '[2024-01-01,2024-01-31]');
INSERT INTO rk VALUES ('[1,2]', '{[5,6)}', NULL);
INSERT INTO rk VALUES ('empty', '{[1,1]}', NULL);
INSERT INTO rk VALUES ('(0,0)', '{}', NULL);
INSERT INTO rk VALUES ('(,)', '{(,)}', 'empty');
INSERT INTO rk VALUES (NULL, NULL, NULL);
SELECT * FROM rk ORDER BY r;
SELECT * FROM rk ORDER BY m DESC;
SELECT r, count(*) FROM (VALUES ('[1,3)'::int4range), ('[1,2]'), ('(0,3)'), ('empty'), ('(5,5)')) s(r) GROUP BY r ORDER BY r;
SELECT DISTINCT d FROM (VALUES ('[2024-01-01,2024-01-02]'::daterange), ('[2024-01-01,2024-01-03)'), ('(2023-12-31,2024-01-02]')) s(d);
SELECT * FROM rk WHERE r = '[1,2]';
SELECT * FROM rk WHERE r @> 2;
SELECT * FROM rk WHERE r < '[1,3)' ORDER BY r;
UPDATE rk SET r = '[10,20)' WHERE r = 'empty';
INSERT INTO rk VALUES ('[1,3)', '{[9,10)}', NULL) ON CONFLICT (r) DO UPDATE SET d = '[2025-01-01,)';
SELECT * FROM rk ORDER BY r;
CREATE INDEX rk_lower ON rk (lower(r));
SELECT r FROM rk WHERE lower(r) = 1;
COPY rk TO STDOUT;
CREATE TABLE rk2 (LIKE rk);
COPY rk2 FROM STDIN;
[1,5)	{[1,2),[3,4)}	[2024-01-01,2024-02-01)
(1,5]	{[3,4),[1,2)}	\N
empty	{}	empty
\.
SELECT * FROM rk2 ORDER BY r;
DROP TABLE rk, rk2;

-- user ranges
CREATE TYPE fr AS RANGE (subtype = float8, subtype_diff = float8mi);
SELECT fr(1, 2), fr(1, 1, '[]'), fr(1, 1), fr('-Infinity', 'Infinity', '[]'), fr('NaN', 'NaN', '[]');
SELECT fr(2, 1);
SELECT '[1.5, 2.5]'::fr @> 2.0::float8, fr(1,2) * fr(1.5, 3), frmultirange(fr(1,2), fr(3,4));
CREATE TYPE tr AS RANGE (subtype = text, collation = "C");
SELECT tr('a', 'b'), tr('b', 'a');
SELECT tr('B', 'a'), tr('a', 'B');
CREATE TYPE ir AS RANGE (subtype = int4);
SELECT ir(1, 3, '[]'), ir(1, 3, '[]') = ir(1, 4), ir(1, 3, '[]') @> 3;
CREATE TYPE ir2 AS RANGE (subtype = int4, multirange_type_name = ir2_multi);
SELECT ir2_multi(ir2(1, 2)), pg_typeof(ir2_multi());
CREATE TYPE ir3 AS RANGE (subtype = int4, multirange_type_name = ir2_multi);
CREATE TYPE ir4 AS RANGE (subtype = int4[]);
SELECT ir4('{1}', '{2}'), ir4('{1}', '{1,0}');
CREATE TYPE ir5 AS RANGE (subtype = nosuch);
CREATE TYPE ir6 AS RANGE (subtype = int4, subtype_diff = float8mi);
CREATE TYPE ir7 AS RANGE (subtype = int4, nosuch = 1);
CREATE TYPE ir8 AS RANGE ();
CREATE TYPE ir9 AS RANGE (subtype = json);
CREATE TABLE ur (a ir PRIMARY KEY, b fr[]);
INSERT INTO ur VALUES (ir(1, 2), ARRAY[fr(1, 2), 'empty']), (ir(1, 1, '[]'), NULL);
SELECT a, b, a::text FROM ur ORDER BY a;
DROP TYPE ir;
DROP TYPE ir CASCADE;
SELECT * FROM ur;
SELECT typname, typtype FROM pg_type WHERE typname IN ('fr', 'frmultirange', '_fr', 'tr', 'ir2', 'ir2_multi') ORDER BY 1;
SELECT rngtypid::regtype, rngsubtype::regtype, rngmultitypid::regtype FROM pg_range WHERE rngtypid::regtype::text IN ('fr', 'tr', 'ir2') ORDER BY 1;
DROP TABLE ur;
DROP TYPE fr, tr, ir2;

-- functions over ranges and polymorphism
CREATE FUNCTION rl(r anyrange) RETURNS anyelement LANGUAGE sql AS 'SELECT lower(r)';
SELECT rl(int4range(3, 5)), rl(numrange(1.5, 2)), rl('empty'::int4range);
SELECT rl(NULL::int4range);
SELECT rl('[1,2)');
CREATE FUNCTION rm(m anymultirange) RETURNS anyrange LANGUAGE sql AS 'SELECT range_merge(m)';
SELECT rm('{[1,2), [5,6)}'::int4multirange);
CREATE FUNCTION rbad(x anyelement) RETURNS anyrange LANGUAGE sql AS 'SELECT NULL';
CREATE FUNCTION rcompat(a anycompatiblerange, b anycompatible) RETURNS anycompatible LANGUAGE sql AS 'SELECT lower(a) + b';
SELECT rcompat(int4range(1, 2), 1.5), rcompat(int4range(1, 2), 1);
DROP FUNCTION rl, rm, rcompat;
SELECT int4range(1, 5) @> generate_series(0, 6) AS x;
SELECT r, r && int4range(3, 4) FROM unnest(ARRAY[int4range(1, 3), int4range(3, 5), 'empty']) r;
SELECT array_agg(r ORDER BY r) FROM unnest('{"[3,4)","[1,2)",empty}'::int4range[]) r;
SELECT '{"[1,2)","(,5]"}'::int4range[], ARRAY['[1,2)'::int4range] @> ARRAY['[1,1]'::int4range];
SELECT to_json(int4range(1,2)), to_jsonb('{[1,2)}'::int4multirange), row_to_json(row(daterange('2024-01-01', NULL)));
SELECT int4range(1, 5)::text::int4range, numrange(1, 5)::text, int4range(1, 5)::numrange;
SELECT int4range(1, 5)::int8range;
SELECT pg_typeof(int4range(1,2) + int4range(2,3)), pg_typeof(range_agg(int4range(1,2)));
SELECT range_minus_multi(int4range(1, 10), int4range(3, 5));
SELECT int4range(1, 10) - int4range(3, 5);
-- H-R9 after the fixes: domains, implicit casts, subtypes
CREATE DOMAIN posint AS int CHECK (VALUE > 0);
SELECT int4range(1::posint, 5::posint), int4range(1, 5) @> 3::posint;
SELECT int4range(1::smallint, 5::smallint), int4range(1, 5) @> 3::smallint;
SELECT numrange(1, 5::bigint), numrange(1, 5) @> 3::numeric;
SELECT daterange('2024-01-01'::timestamp, '2024-01-05');
SELECT tsrange('2024-01-01'::date, '2024-01-05'::date), tsrange('2024-01-01', '2024-01-05') @> '2024-01-02'::date;
SELECT tstzrange('2024-01-01'::timestamp, NULL) @> now();
SELECT int8range(1, 5::int4) @> 3::int8, int8range(1, 5) @> 3;
SELECT '[1,5)'::int4range::text::numrange, int4range(1, 5)::int4multirange::text;
SELECT int4range(1, 5)::int8multirange;
SELECT '{[1,5)}'::int4multirange::nummultirange;
SELECT min(m) FROM (VALUES ('{[1,2)}'::int4multirange)) s(m);
SELECT greatest(int4range(1,2), int4range(3,4)), least('empty'::int4range, int4range(1,2));
SELECT int4range(1,2) IN (int4range(1,2), '[1,1]'), 'empty'::int4range = ANY (ARRAY['(1,1)'::int4range]);
SELECT CASE WHEN true THEN int4range(1,2) ELSE '[3,4)' END, COALESCE(NULL, '[5,6)'::int4range);
SELECT int4range(1,2) UNION SELECT '[1,1]' ORDER BY 1;
SELECT int4range(1,2) UNION SELECT numrange(1,2);
CREATE TYPE posr AS RANGE (subtype = posint);
SELECT posr(1, 3), posr(0, 3);
DROP TYPE posr;
DROP DOMAIN posint;
