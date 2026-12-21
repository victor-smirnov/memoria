-- FTS1 (docs/sql-fts-extensions-design.md): tsvector and tsquery, their
-- operators and functions, in tables, indexes, arrays and the catalog.
SET extra_float_digits = 0;

-- input, output, casts
SELECT 'fat:1A cat:2B,4C sat rat:3'::tsvector;
SELECT 'a:16383 b:16384 c:0'::tsvector;
SELECT 'a:1,1,1 a:2'::tsvector;
SELECT 'Ab aB'::tsvector, 'жёлтый:1 ёж'::tsvector;
SELECT 'a:1x'::tsvector;
SELECT 'a:'::tsvector;
SELECT ''::tsvector, ' '::tsvector;
SELECT ''::tsquery;
SELECT 'a & '::tsquery;
SELECT '(a'::tsquery;
SELECT 'a <0> b'::tsquery, 'a <16384> b'::tsquery;
SELECT 'a <16385> b'::tsquery;
SELECT 'a:* & b:AB* | !c:D'::tsquery;
SELECT 'a:Z'::tsquery;
SELECT 'fat:1A cat:2'::tsvector::text, 'a & b'::tsquery::text;
SELECT 'x y'::text::tsvector, ('a | b'::varchar)::tsquery;
SELECT pg_typeof('a'::tsvector), pg_typeof('a'::tsquery), pg_typeof('a'::tsvector @@ 'a');
SELECT pg_input_is_valid('a & (b', 'tsquery'), pg_input_is_valid('a:1A', 'tsvector');
SELECT * FROM pg_input_error_info('a & (b', 'tsquery');

-- operators
SELECT 'a:1 b:2'::tsvector || 'c:1 a:3'::tsvector;
SELECT 'a:1'::tsvector || 'b'::tsvector, 'a'::tsvector || ''::tsvector;
SELECT 'a'::tsquery || 'b', 'a'::tsquery && 'b | c', !! 'a & b'::tsquery, !!'a'::tsquery;
SELECT 'a'::tsquery <-> 'b <-> c', tsquery_phrase('a', 'b', 3), tsquery_phrase('a', 'b', -1);
SELECT 'a & b'::tsquery @> 'b'::tsquery, 'a'::tsquery <@ 'a | b', 'a | b'::tsquery @> 'c';
SELECT 'cat:1 fat:2'::tsvector @@ 'cat & fat', 'cat & !rat'::tsquery @@ 'cat:1 fat:2'::tsvector;
SELECT 'cat:1 fat:2'::tsvector @@ 'fat <-> cat', 'cat:1 fat:2'::tsvector @@ 'cat <-> fat';
SELECT 'cat:1A fat:2'::tsvector @@ 'cat:A', 'cat:1A fat:2'::tsvector @@ 'fat:A', 'catalog:1'::tsvector @@ 'cat:*';
SELECT 'a b'::tsvector @@ 'a'::tsvector;
SELECT 'a'::tsquery @@ 'a'::tsquery;
SELECT 'a'::tsvector + 'b'::tsvector;
SELECT 'a b'::tsvector || 'c'::text;
SELECT 'a'::tsquery = 'a:A'::tsquery, 'a'::tsquery = 'a:*'::tsquery, 'a & b'::tsquery = 'b & a'::tsquery;
SELECT 'a:1 b:2'::tsvector = 'b:2 a:1'::tsvector, 'a:1'::tsvector = 'a:1A'::tsvector, 'a:1'::tsvector <> 'a'::tsvector;

-- functions
SELECT length('a:1 b c:3,4'::tsvector), length(''::tsvector), length('abc');
SELECT strip('a:1A b:2B'::tsvector), strip(''::tsvector);
SELECT setweight('a:1 b:2 c'::tsvector, 'A'), setweight('a:1 b:2 c'::tsvector, 'b', '{a,c}');
SELECT setweight('a:1'::tsvector, 'x');
SELECT setweight('a:1'::tsvector, 'A', '{a,NULL}');
SELECT ts_delete('a:1 b:2 c:3'::tsvector, 'b'), ts_delete('a b c'::tsvector, ARRAY['a', 'x']), ts_delete('a b'::tsvector, '{a,NULL}');
SELECT tsvector_to_array('a:1 b c'::tsvector), array_to_tsvector(ARRAY['b', 'a', 'b']);
SELECT array_to_tsvector('{a,NULL}');
SELECT array_to_tsvector('{a,""}');
SELECT ts_filter('a:1A b:2B,3C c:4D d'::tsvector, '{a,c}'), ts_filter('a:1A'::tsvector, '{x}');
SELECT ts_filter('a:1A'::tsvector, '{a,NULL}');
SELECT numnode('a & b | !c'::tsquery), numnode(''::tsquery), querytree('a & !b | c'::tsquery), querytree('!a'::tsquery);
SELECT ts_rewrite('a & b'::tsquery, 'a'::tsquery, 'x | y'::tsquery), ts_rewrite('a & b'::tsquery, 'a & b'::tsquery, 'c'::tsquery);
CREATE TABLE aliases(t tsquery, s tsquery);
INSERT INTO aliases VALUES ('supernova', 'supernovae | sn'), ('crab', 'crab | nebula');
SELECT ts_rewrite('supernova & crab'::tsquery, 'SELECT t, s FROM aliases');
SELECT ts_rewrite('supernova'::tsquery, 'SELECT t FROM aliases');
SELECT ts_rewrite('a'::tsquery, 'SELECT 1, 2');
SELECT ts_rank('a:1 b:2 c:3'::tsvector, 'a & b'), ts_rank('a:1 b:2 c:3'::tsvector, 'a & b', 1), ts_rank('{0.1,0.2,0.4,1.0}', 'a:1A b:2'::tsvector, 'a | b', 2|4);
SELECT ts_rank_cd('a:1 b:2 c:3'::tsvector, 'a & b'), ts_rank_cd('a:1 b:5 c:3'::tsvector, 'a & b', 32), ts_rank_cd(ARRAY[0.1, 0.2, 0.4, 1.0], 'a:1A b:2'::tsvector, 'a <-> b');
SELECT ts_rank('{0.1,0.2}', 'a'::tsvector, 'a');
SELECT ts_rank('{0.1,0.2,0.3,NULL}', 'a'::tsvector, 'a');
SELECT ts_rank('{0.1,0.2,0.3,1.1}', 'a'::tsvector, 'a');
SELECT ts_rank('{{0.1,0.2},{0.3,0.4}}', 'a'::tsvector, 'a');
SELECT strip(NULL), length(NULL::tsvector), ts_rank(NULL, 'a');
SELECT strip('a b');
SELECT setweight('a', 'A');
SELECT * FROM unnest('a:1A,2 b c:3D'::tsvector) WITH ORDINALITY;
SELECT u.lexeme, u.weights[1] FROM unnest('x:5B y'::tsvector) u;
SELECT unnest('a:1 b'::tsvector), 1;

-- tables, order, grouping, indexes
CREATE TABLE docs(id int PRIMARY KEY, v tsvector, q tsquery);
INSERT INTO docs VALUES (1, 'a:1 b:2', 'a'), (2, 'b:2 a:1', 'a:A'), (3, 'a b', 'a & b'),
  (4, 'c:1,2,3', 'b & a'), (5, '', ''), (6, 'a:1A b:2', 'a <-> b'), (7, NULL, NULL), (8, 'z', 'a <2> b');
SELECT id, v FROM docs ORDER BY v, id;
SELECT id, q FROM docs ORDER BY q DESC, id;
SELECT v, count(*) FROM docs GROUP BY v ORDER BY v;
SELECT array_agg(id ORDER BY id), count(*) FROM docs GROUP BY q ORDER BY q;
SELECT DISTINCT v FROM docs ORDER BY v;
SELECT min(v), max(v), min(q), max(q) FROM docs;
SELECT id FROM docs WHERE v @@ 'a & b' ORDER BY id;
SELECT id FROM docs WHERE v = 'a:1 b:2' ORDER BY id;
CREATE INDEX docs_v ON docs(v);
CREATE INDEX docs_q ON docs(q);
SELECT id FROM docs WHERE v = 'b:2 a:1' ORDER BY id;
SELECT id FROM docs WHERE q = 'a' ORDER BY id;
SELECT id FROM docs WHERE v > 'a b' ORDER BY id;
CREATE TABLE uq(v tsvector UNIQUE);
INSERT INTO uq VALUES ('a:1 b:2');
INSERT INTO uq VALUES ('b:2 a:1');
UPDATE docs SET v = v || 'n:9' WHERE id = 3 RETURNING id, v;
SELECT ARRAY['a:1'::tsvector, 'b'], ARRAY['a & b'::tsquery], '{"a b",c}'::tsvector[];
SELECT (ARRAY['a:1'::tsvector, 'b'])[2], pg_typeof(ARRAY['a'::tsquery]);
SELECT ROW('a'::tsvector, 'b'::tsquery);
SELECT 'a b'::tsvector IN ('b a', 'c'), 'a'::tsquery IN ('a:B');
SELECT v FROM docs WHERE id < 3 UNION SELECT v FROM docs WHERE id < 5 ORDER BY 1;
SELECT typname, typcategory, typlen, typstorage, typalign, typarray::regtype FROM pg_type WHERE typname IN ('tsvector', 'tsquery') ORDER BY 1;
SELECT 'tsvector'::regtype::oid, 'tsquery'::regtype::oid, '_tsvector'::regtype, '_tsquery'::regtype;
