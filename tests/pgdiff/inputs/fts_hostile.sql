--
-- N-R2 (docs/extensions-partitions-review.md): tsvector / tsquery input and
-- output, operators, ranking and the vector functions at their edges.
--

-- tsvector input: quoting, escapes, weights, positions, duplicates, empty.
SELECT ''::tsvector;
SELECT ' '::tsvector;
SELECT 'a'::tsvector;
SELECT 'b a c a'::tsvector;
SELECT 'a:1 a:2 a:1'::tsvector;
SELECT 'a:3,1,2,2'::tsvector;
SELECT 'a:1A,1B,1C'::tsvector;
SELECT 'a:1D'::tsvector;
SELECT 'a:1E'::tsvector;
SELECT 'a:0'::tsvector;
SELECT 'a:16383'::tsvector;
SELECT 'a:16384'::tsvector;
SELECT 'a:99999999'::tsvector;
SELECT 'a:-1'::tsvector;
SELECT 'a:'::tsvector;
SELECT 'a:1,'::tsvector;
SELECT 'a:,1'::tsvector;
SELECT '''a b'':1 ''c''''d'''::tsvector;
SELECT E'\\a\\:b'::tsvector;
SELECT 'a\'::tsvector;
SELECT '''unterminated'::tsvector;
SELECT ''''::tsvector;
SELECT ':1'::tsvector;
SELECT 'a b:1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31,32,33,34,35,36,37,38,39,40,41,42,43,44,45,46,47,48,49,50,51,52,53,54,55,56,57,58,59,60,61,62,63,64,65,66,67,68,69,70,71,72,73,74,75,76,77,78,79,80,81,82,83,84,85,86,87,88,89,90,91,92,93,94,95,96,97,98,99,100,101,102,103,104,105,106,107,108,109,110,111,112,113,114,115,116,117,118,119,120,121,122,123,124,125,126,127,128,129,130,131,132,133,134,135,136,137,138,139,140,141,142,143,144,145,146,147,148,149,150,151,152,153,154,155,156,157,158,159,160,161,162,163,164,165,166,167,168,169,170,171,172,173,174,175,176,177,178,179,180,181,182,183,184,185,186,187,188,189,190,191,192,193,194,195,196,197,198,199,200,201,202,203,204,205,206,207,208,209,210,211,212,213,214,215,216,217,218,219,220,221,222,223,224,225,226,227,228,229,230,231,232,233,234,235,236,237,238,239,240,241,242,243,244,245,246,247,248,249,250,251,252,253,254,255,256,257,258,259,260'::tsvector;
SELECT length(repeat('x', 2047)::tsvector), length(repeat('x', 2048)::tsvector);
SELECT 'ёжик Ёжик ЁЖИК:1'::tsvector;
SELECT length('a b c a'::tsvector), length(''::tsvector);
SELECT 'a:1 b:2'::tsvector = 'b:2 a:1'::tsvector, 'a'::tsvector < 'b'::tsvector, 'a:1'::tsvector > 'a'::tsvector;
SELECT 'a:1A'::tsvector || 'a:1B b'::tsvector;
SELECT 'a:1 b:3'::tsvector || 'c:1,2'::tsvector;
SELECT ''::tsvector || ''::tsvector, 'a'::tsvector || ''::tsvector;

-- tsquery input: operators, precedence, prefixes, weights, phrase, errors.
SELECT ''::tsquery;
SELECT 'a'::tsquery;
SELECT 'a & b | c'::tsquery;
SELECT 'a | b & c'::tsquery;
SELECT '!a & !!b'::tsquery;
SELECT '!(a | b)'::tsquery;
SELECT 'a <-> b <-> c'::tsquery;
SELECT 'a <2> b'::tsquery;
SELECT 'a <0> b'::tsquery;
SELECT 'a <16384> b'::tsquery;
SELECT 'a <-1> b'::tsquery;
SELECT 'a <-> (b | c)'::tsquery;
SELECT '(a & b) <-> c'::tsquery;
SELECT '!a <-> b'::tsquery;
SELECT 'a:*'::tsquery, 'a:*AB'::tsquery, 'a:BA*'::tsquery, 'a:x'::tsquery;
SELECT 'a & '::tsquery;
SELECT '& a'::tsquery;
SELECT '(a'::tsquery;
SELECT 'a)'::tsquery;
SELECT '()'::tsquery;
SELECT 'a b'::tsquery;
SELECT '!'::tsquery;
SELECT '''a b'' & ''c''''d'''::tsquery;
SELECT 'a <> b'::tsquery;
SELECT 'a <x> b'::tsquery;
SELECT numnode('a & b | !c'::tsquery), numnode(''::tsquery);
SELECT querytree('!a & b'::tsquery), querytree('!a'::tsquery), querytree('!a | !b'::tsquery);
SELECT 'a'::tsquery && 'b'::tsquery, 'a'::tsquery || 'b | c'::tsquery, !! 'a & b'::tsquery;
SELECT ''::tsquery && 'a'::tsquery, ''::tsquery || ''::tsquery;
SELECT tsquery_phrase('a', 'b'), tsquery_phrase('a & b', 'c | d', 3), tsquery_phrase('a', 'b', 0);
SELECT tsquery_phrase('a', 'b', -1);
SELECT 'a & b'::tsquery @> 'a'::tsquery, 'a'::tsquery <@ 'a & b'::tsquery, 'a'::tsquery @> 'a & b'::tsquery;
SELECT 'a'::tsquery = 'a'::tsquery, 'a & b'::tsquery < 'b & a'::tsquery;

-- @@ at its edges: phrases with positions, negations, prefixes, weights, no positions.
SELECT 'a:1 b:2'::tsvector @@ 'a <-> b';
SELECT 'a:1 b:3'::tsvector @@ 'a <-> b', 'a:1 b:3'::tsvector @@ 'a <2> b';
SELECT 'a b'::tsvector @@ 'a <-> b';
SELECT 'a:1 b:2'::tsvector @@ 'b <-> a';
SELECT 'a:1 b:1'::tsvector @@ 'a <0> b';
SELECT 'a:1 b:2 c:3'::tsvector @@ 'a <-> (b | x) <-> c';
SELECT 'a:1 b:2 c:3'::tsvector @@ 'a <-> !x <-> c', 'a:1 b:2 c:3'::tsvector @@ 'a <-> !b <-> c';
SELECT 'a:1 b:2'::tsvector @@ '!a <-> b', 'a:1 b:2'::tsvector @@ '!x <-> b';
SELECT 'a:1 c:3'::tsvector @@ 'a <-> !b';
SELECT 'apple:1'::tsvector @@ 'app:*', 'apple:1'::tsvector @@ 'apple:*', 'ap:1'::tsvector @@ 'app:*';
SELECT 'a:1A b:2'::tsvector @@ 'a:A', 'a:1A b:2'::tsvector @@ 'a:B', 'a:1A b:2'::tsvector @@ 'b:D', 'a b'::tsvector @@ 'a:A';
SELECT 'a:1A,2B'::tsvector @@ 'a:B <-> a:A';
SELECT ''::tsvector @@ ''::tsquery, 'a'::tsvector @@ ''::tsquery, ''::tsvector @@ '!a'::tsquery;
SELECT 'a'::tsvector @@ '!a', 'a'::tsvector @@ '!b', 'a'::tsvector @@ '!!a';
SELECT 'a'::tsvector @@ NULL::tsquery, NULL::tsvector @@ 'a'::tsquery;
SELECT 'a' @@ 'a', 'a b' @@ 'a & b'::tsquery;
SELECT to_tsvector('simple', 'a b a') @@ 'a <2> a', to_tsvector('simple', 'a b a') @@ 'a <-> a';
SELECT to_tsvector('simple', 'one two three four') @@ phraseto_tsquery('simple', 'two three');
SELECT to_tsvector('simple', 'one two three four') @@ phraseto_tsquery('simple', 'three two');

-- Vector functions.
SELECT setweight('a:1 b:2C'::tsvector, 'A'), setweight('a:1 b:2'::tsvector, 'b', '{a}'), setweight('a b'::tsvector, 'C');
SELECT setweight('a:1'::tsvector, 'X');
SELECT setweight('a:1 b:2'::tsvector, 'A', '{b, NULL}');
SELECT strip('a:1A b:2,3'::tsvector), strip(''::tsvector);
SELECT ts_delete('a:1 b:2 c:3'::tsvector, 'b'), ts_delete('a b c'::tsvector, ARRAY['a', 'c', 'x']), ts_delete('a b'::tsvector, ARRAY['a', NULL]);
SELECT ts_filter('a:1A b:2B c:3 d'::tsvector, '{a,b}'), ts_filter('a:1A b:2B'::tsvector, '{d}');
SELECT ts_filter('a:1A'::tsvector, '{x}');
SELECT ts_filter('a:1A'::tsvector, '{NULL}');
SELECT tsvector_to_array('c a:1 b:2A'::tsvector), array_to_tsvector(ARRAY['b', 'a', 'b']);
SELECT array_to_tsvector(ARRAY['a', NULL]);
SELECT array_to_tsvector(ARRAY['a', '']);
SELECT * FROM unnest('c:3 a:1A,2B b'::tsvector);
SELECT * FROM unnest(''::tsvector);

-- Ranking: weights arrays, normalizations, empty vectors and queries.
SELECT ts_rank('a:1 b:2'::tsvector, 'a'), ts_rank('a:1 b:2'::tsvector, 'a & b'), ts_rank('a:1 b:2'::tsvector, 'a | x');
SELECT ts_rank(''::tsvector, 'a'), ts_rank('a'::tsvector, ''::tsquery);
SELECT ts_rank('a b'::tsvector, 'a'), ts_rank('a:1A'::tsvector, 'a'), ts_rank('{0.1, 0.2, 0.4, 1.0}', 'a:1A'::tsvector, 'a');
SELECT ts_rank('{0.1, 0.2}', 'a:1'::tsvector, 'a');
SELECT ts_rank('{0.1, 0.2, 0.4, 2.0}', 'a:1'::tsvector, 'a');
SELECT ts_rank('{0.1, 0.2, 0.4, NULL}', 'a:1'::tsvector, 'a');
SELECT ts_rank('{-0.1, 0.2, 0.4, 1}', 'a:1'::tsvector, 'a');
SELECT n, ts_rank('a:1 b:2,5 c:9'::tsvector, 'a | b', n) FROM unnest(ARRAY[0, 1, 2, 4, 8, 16, 32, 33, 63]) n;
SELECT ts_rank('a:1'::tsvector, 'a', -1);
SELECT ts_rank_cd('a:1 b:2'::tsvector, 'a & b'), ts_rank_cd('a:1 b:9'::tsvector, 'a & b'), ts_rank_cd('a b'::tsvector, 'a & b');
SELECT ts_rank_cd('a:1 b:2 a:5 b:6'::tsvector, 'a <-> b'), ts_rank_cd('a:1 b:2'::tsvector, '!a');
SELECT n, ts_rank_cd('a:1 b:2,5 c:9'::tsvector, 'a | b', n) FROM unnest(ARRAY[0, 1, 2, 4, 8, 16, 32, 63]) n;
SELECT ts_rank_cd('{0, 0, 0, 0}', 'a:1 b:2'::tsvector, 'a & b');

-- ts_rewrite: plain, by a query, the target missing, empty results.
SELECT ts_rewrite('a & b'::tsquery, 'a'::tsquery, 'c'::tsquery);
SELECT ts_rewrite('a & b'::tsquery, 'a & b'::tsquery, 'x | y'::tsquery);
SELECT ts_rewrite('a & b & c'::tsquery, 'a & c'::tsquery, 'z'::tsquery);
SELECT ts_rewrite('a & b'::tsquery, 'x'::tsquery, 'y'::tsquery);
SELECT ts_rewrite('a & b'::tsquery, 'a'::tsquery, ''::tsquery);
SELECT ts_rewrite('a'::tsquery, 'a'::tsquery, ''::tsquery);
SELECT ts_rewrite('a <-> b'::tsquery, 'b'::tsquery, 'c | d'::tsquery);
SELECT ts_rewrite('!a'::tsquery, 'a'::tsquery, 'b & c'::tsquery);
CREATE TABLE aliases (t tsquery, s tsquery);
INSERT INTO aliases VALUES ('a', 'x'), ('b', 'y | z'), ('x', 'loop');
SELECT ts_rewrite('a & b'::tsquery, 'SELECT t, s FROM aliases');
SELECT ts_rewrite('a & b'::tsquery, 'SELECT t FROM aliases');
SELECT ts_rewrite('a & b'::tsquery, 'SELECT 1, 2');
SELECT ts_rewrite('a & b'::tsquery, 'SELECT t, s FROM aliases WHERE false');
SELECT ts_rewrite('a & b'::tsquery, 'SELECT NULL::tsquery, s FROM aliases');
SELECT ts_rewrite('a & b'::tsquery, 'not sql');
DROP TABLE aliases;

-- Conversions and helpers.
SELECT to_tsquery('simple', 'a & b:*'), to_tsquery('simple', ''), to_tsquery('simple', '!'), plainto_tsquery('simple', '');
SELECT to_tsquery('simple', 'a & '), to_tsquery('simple', 'a <-> <-> b');
SELECT plainto_tsquery('simple', 'The & quick | ! brown'), phraseto_tsquery('simple', 'a a a'), websearch_to_tsquery('simple', '"a b" or -c d');
SELECT websearch_to_tsquery('simple', '"""'), websearch_to_tsquery('simple', '- - -'), websearch_to_tsquery('simple', 'or or'), websearch_to_tsquery('simple', '"a" -"b c"');
SELECT to_tsvector('simple', ''), to_tsvector('simple', NULL), to_tsvector('simple', 'Hello, HELLO hello!');
SELECT to_tsvector('simple', repeat('word ', 300))::text = to_tsvector('simple', repeat('word ', 300))::text;
SELECT length(to_tsvector('simple', repeat('w ', 20000)));
SELECT 'a:1'::tsvector::text, 'a & b'::tsquery::text, '"a"'::text::tsvector;
SELECT 'a'::tsvector::tsquery;
