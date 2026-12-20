--
-- N-R1 (docs/extensions-partitions-review.md): CREATE / DROP / ALTER EXTENSION,
-- pg_trgm's functions and settings at their edges, its indexes against scans.
--

-- Extensions: unknown, twice, IF NOT EXISTS, schemas, versions, in a transaction.
CREATE EXTENSION no_such_ext;
CREATE EXTENSION IF NOT EXISTS no_such_ext;
DROP EXTENSION no_such_ext;
DROP EXTENSION IF EXISTS no_such_ext;
SELECT similarity('abc', 'abd');
BEGIN;
CREATE EXTENSION pg_trgm;
SELECT similarity('abc', 'abd');
ROLLBACK;
SELECT similarity('abc', 'abd');
CREATE SCHEMA ext;
CREATE EXTENSION pg_trgm SCHEMA ext;
SELECT similarity('abc', 'abd');
SELECT ext.similarity('abc', 'abd');
SELECT 'abc' OPERATOR(ext.%) 'abd';
SELECT extname, extversion, nspname FROM pg_extension e JOIN pg_namespace n ON n.oid = e.extnamespace WHERE extname = 'pg_trgm';
CREATE EXTENSION pg_trgm;
CREATE EXTENSION IF NOT EXISTS pg_trgm;
ALTER EXTENSION pg_trgm SET SCHEMA public;
SELECT similarity('abc', 'abd');
SELECT extname, nspname FROM pg_extension e JOIN pg_namespace n ON n.oid = e.extnamespace WHERE extname = 'pg_trgm';
DROP SCHEMA ext;
ALTER EXTENSION pg_trgm UPDATE;
ALTER EXTENSION pg_trgm UPDATE TO '1.6';
ALTER EXTENSION pg_trgm UPDATE TO '9.9';
CREATE EXTENSION pg_trgm VERSION '9.9';
DROP EXTENSION pg_trgm;
CREATE EXTENSION pg_trgm VERSION '1.6';
SELECT extversion FROM pg_extension WHERE extname = 'pg_trgm';
DROP EXTENSION pg_trgm, pg_trgm;
CREATE EXTENSION pg_trgm;

-- A dependent object: a view, a function, an index; DROP RESTRICT and CASCADE.
CREATE TABLE d (id int, s text);
CREATE VIEW dv AS SELECT id, similarity(s, 'x') AS sim FROM d;
CREATE INDEX d_s ON d USING gin (s gin_trgm_ops);
DROP EXTENSION pg_trgm;
BEGIN;
DROP EXTENSION pg_trgm CASCADE;
SELECT relname FROM pg_class WHERE relname IN ('dv', 'd_s', 'd') ORDER BY 1;
ROLLBACK;
SELECT relname FROM pg_class WHERE relname IN ('dv', 'd_s', 'd') ORDER BY 1;
DROP VIEW dv;
DROP TABLE d;

-- Functions at their edges.
SELECT show_trgm('');
SELECT show_trgm('a');
SELECT show_trgm('ab');
SELECT show_trgm('  a  b  ');
SELECT show_trgm('A-B_c.d');
SELECT show_trgm('Ёж ёжик ЁЖИК');
SELECT show_trgm('a''b"c');
SELECT show_trgm(repeat('x', 1000)) = show_trgm('xxx');
SELECT similarity('', '');
SELECT similarity('a', '');
SELECT similarity('', 'a');
SELECT similarity(NULL, 'a');
SELECT similarity('abc', 'ABC');
SELECT similarity('word', 'two words');
SELECT word_similarity('word', 'two words');
SELECT strict_word_similarity('word', 'two words');
SELECT word_similarity('', 'abc'), word_similarity('abc', '');
SELECT strict_word_similarity('', ''), strict_word_similarity('a', 'a');
SELECT word_similarity('ab cd', 'xab cdx');
SELECT strict_word_similarity('ab cd', 'xab cdx');
SELECT similarity_dist('abc', 'abd'), word_similarity_dist_op('abc', 'xabc');
SELECT 'abc' <-> 'abd', 'abc' <<-> 'xabc', 'abc' <<<-> 'xabc', 'xabc' <->> 'abc', 'xabc' <->>> 'abc';
SELECT 'abc' % NULL, NULL % 'abc';

-- Settings: bounds, types, RESET, set_limit / show_limit.
SET pg_trgm.similarity_threshold = 0;
SELECT 'a' % 'b', '' % '';
SET pg_trgm.similarity_threshold = 1;
SELECT 'abc' % 'abc', 'abc' % 'abcd';
SET pg_trgm.similarity_threshold = 1.5;
SET pg_trgm.similarity_threshold = -0.1;
SET pg_trgm.similarity_threshold = 'abc';
SET pg_trgm.word_similarity_threshold = 0.0001;
SHOW pg_trgm.word_similarity_threshold;
RESET pg_trgm.similarity_threshold;
RESET pg_trgm.word_similarity_threshold;
SHOW pg_trgm.similarity_threshold;
SELECT set_limit(0.5);
SELECT show_limit();
SELECT set_limit(2);
SELECT set_limit(-1);
SELECT show_limit();
SELECT set_limit(0.3);
SET pg_trgm.no_such_setting = 1;
SHOW pg_trgm.no_such_setting;
BEGIN;
SET LOCAL pg_trgm.similarity_threshold = 0.9;
SELECT 'abc' % 'abd';
COMMIT;
SELECT 'abc' % 'abd';

-- Indexes against scans: the same rows, whatever the pattern.
CREATE TABLE t (id int PRIMARY KEY, s text, v varchar(40));
INSERT INTO t VALUES
  (1, 'apple pie', 'apple pie'), (2, 'Apple Pie', 'Apple Pie'), (3, 'pineapple', 'pineapple'),
  (4, 'a%b_c\d', 'a%b_c\d'), (5, '', ''), (6, NULL, NULL), (7, 'ab', 'ab'),
  (8, 'ёжик в тумане', 'ёжик в тумане'), (9, 'ЁЖИК', 'ЁЖИК'), (10, 'abcabcabc', 'abcabcabc'),
  (11, 'x y z', 'x y z'), (12, 'foo.bar@baz.com', 'foo.bar@baz.com'), (13, 'aaa', 'aaa'),
  (14, 'test-case', 'test-case'), (15, 'aaaa bbbb', 'aaaa bbbb'), (16, 'line1
line2', 'line1
line2');
CREATE INDEX t_s ON t USING gin (s gin_trgm_ops);
CREATE INDEX t_v ON t USING gist (v gist_trgm_ops);
SET enable_seqscan = off;
SELECT id FROM t WHERE s LIKE '%' ORDER BY id;
SELECT id FROM t WHERE s LIKE '' ORDER BY id;
SELECT id FROM t WHERE s LIKE '%%%' ORDER BY id;
SELECT id FROM t WHERE s LIKE '_' ORDER BY id;
SELECT id FROM t WHERE s LIKE '__' ORDER BY id;
SELECT id FROM t WHERE s LIKE '%\%%' ORDER BY id;
SELECT id FROM t WHERE s LIKE '%\_%' ORDER BY id;
SELECT id FROM t WHERE s LIKE '%\\%' ORDER BY id;
SELECT id FROM t WHERE s LIKE '%c\' ORDER BY id;
SELECT id FROM t WHERE s LIKE '%b!_c%' ESCAPE '!' ORDER BY id;
SELECT id FROM t WHERE s ILIKE '%APPLE%' ORDER BY id;
SELECT id FROM t WHERE s ILIKE '%ёжик%' ORDER BY id;
SELECT id FROM t WHERE s ILIKE 'apple%' ORDER BY id;
SELECT id FROM t WHERE s NOT LIKE '%apple%' ORDER BY id;
SELECT id FROM t WHERE v LIKE '%apple%' ORDER BY id;
SELECT id FROM t WHERE v ILIKE '%ЁЖ%' ORDER BY id;
SELECT id FROM t WHERE s = 'ab' ORDER BY id;
SELECT id FROM t WHERE s = '' ORDER BY id;
SELECT id FROM t WHERE s ~ 'apple' ORDER BY id;
SELECT id FROM t WHERE s ~* 'APPLE' ORDER BY id;
SELECT id FROM t WHERE s ~ '^apple' ORDER BY id;
SELECT id FROM t WHERE s ~ 'pie$' ORDER BY id;
SELECT id FROM t WHERE s ~ '(abc){3}' ORDER BY id;
SELECT id FROM t WHERE s ~ '(abc)\1' ORDER BY id;
SELECT id FROM t WHERE s ~ 'app(?=le)' ORDER BY id;
SELECT id FROM t WHERE s ~ 'app(?!le)' ORDER BY id;
SELECT id FROM t WHERE s ~ '(?<=pine)apple' ORDER BY id;
SELECT id FROM t WHERE s ~ '\mpie\M' ORDER BY id;
SELECT id FROM t WHERE s ~ '\ypie' ORDER BY id;
SELECT id FROM t WHERE s ~ 'a{3,}' ORDER BY id;
SELECT id FROM t WHERE s ~ 'a{2}' ORDER BY id;
SELECT id FROM t WHERE s ~ '[[:upper:]]{3}' ORDER BY id;
SELECT id FROM t WHERE s ~* '[[:upper:]]{3}' ORDER BY id;
SELECT id FROM t WHERE s ~ 'line1.line2' ORDER BY id;
SELECT id FROM t WHERE s ~ '(?n)line1.line2' ORDER BY id;
SELECT id FROM t WHERE s ~ '(?i)APPLE' ORDER BY id;
SELECT id FROM t WHERE s ~ '(?x) a p p l e' ORDER BY id;
SELECT id FROM t WHERE s ~ '***=a%b' ORDER BY id;
SELECT id FROM t WHERE s ~ '***:apple' ORDER BY id;
SELECT id FROM t WHERE s ~ '(?b)a\{2\}' ORDER BY id;
SELECT id FROM t WHERE s ~ '(?e)a{2}' ORDER BY id;
SELECT id FROM t WHERE s ~ 'тумане' ORDER BY id;
SELECT id FROM t WHERE s ~* 'ТУМАНЕ' ORDER BY id;
SELECT id FROM t WHERE s ~ 'x y|z' ORDER BY id;
SELECT id FROM t WHERE s ~ '(foo|bar|baz|qux|quux|corge|grault|garply|waldo|fred|plugh|xyzzy|thud)\.' ORDER BY id;
SELECT id FROM t WHERE s ~ '[a-z]+@[a-z]+\.com' ORDER BY id;
SELECT id FROM t WHERE s ~ '' ORDER BY id;
SELECT id FROM t WHERE s ~ '$^' ORDER BY id;
SELECT id FROM t WHERE s ~ '(' ORDER BY id;
SELECT id FROM t WHERE s ~ 'a**' ORDER BY id;
SELECT id FROM t WHERE s ~ '\' ORDER BY id;
SELECT id FROM t WHERE s ~ NULL ORDER BY id;
SELECT id FROM t WHERE s !~ 'apple' ORDER BY id;
SELECT id FROM t WHERE v ~ 'apple' ORDER BY id;
SELECT id FROM t WHERE v ~* 'ёжик' ORDER BY id;
SELECT id FROM t WHERE s % 'apple' ORDER BY id;
SELECT id FROM t WHERE 'apple' <% s ORDER BY id;
SELECT id FROM t WHERE 'apple' <<% s ORDER BY id;
SELECT id FROM t WHERE s % '' ORDER BY id;
SELECT id FROM t WHERE s ~ 'apple' AND s LIKE '%pie%' ORDER BY id;
SELECT id FROM t WHERE s ~ 'apple' OR s ~ 'ёжик' ORDER BY id;
SELECT id FROM t WHERE s ~ ANY (ARRAY['apple', 'ab']) ORDER BY id;
SELECT id FROM t WHERE s LIKE ALL (ARRAY['%a%', '%p%']) ORDER BY id;
PREPARE p(text) AS SELECT id FROM t WHERE s ~ $1 ORDER BY id;
EXECUTE p('apple');
EXECUTE p('(');
EXECUTE p(NULL);
DEALLOCATE p;

-- Changes in a transaction: the index sees them, a rollback forgets them.
BEGIN;
UPDATE t SET s = 'zebra crossing' WHERE id = 1;
INSERT INTO t VALUES (20, 'zebra', 'zebra');
SELECT id FROM t WHERE s ~ 'zebra' ORDER BY id;
DELETE FROM t WHERE id = 20;
SELECT id FROM t WHERE s ~ 'zebra' ORDER BY id;
ROLLBACK;
SELECT id FROM t WHERE s ~ 'zebra|apple' ORDER BY id;

-- Opclasses on wrong types, unknown options, the extension off.
CREATE TABLE w (n int, s text);
CREATE INDEX ON w USING gin (n gin_trgm_ops);
CREATE INDEX ON w USING gist (s gist_trgm_ops (siglen = 0));
CREATE INDEX ON w USING gist (s gist_trgm_ops (siglen = 2025));
CREATE INDEX ON w USING gist (s gist_trgm_ops (foo = 1));
CREATE INDEX ON w USING gin (s gin_trgm_ops (siglen = 8));
CREATE INDEX ON w USING btree (s gin_trgm_ops);
CREATE INDEX ON w USING gin (s gist_trgm_ops);
DROP TABLE w;
RESET enable_seqscan;
DROP TABLE t;
DROP EXTENSION pg_trgm;
SELECT similarity('a', 'b');
SELECT 'a' % 'b';

-- The extension in a schema off the search path: its opclasses and operators qualified.
CREATE SCHEMA ext2;
CREATE EXTENSION pg_trgm SCHEMA ext2;
CREATE TABLE q (id int, s text);
INSERT INTO q VALUES (1, 'apple'), (2, 'banana'), (3, NULL);
CREATE INDEX q_bad ON q USING gin (s gin_trgm_ops);
CREATE INDEX q_s ON q USING gin (s ext2.gin_trgm_ops);
SELECT id FROM q WHERE s % 'apple';
SELECT id FROM q WHERE s OPERATOR(ext2.%) 'apple';
SELECT id FROM q WHERE s ~ 'app' ORDER BY id;
SELECT id FROM q WHERE s LIKE '%nan%' ORDER BY id;
SELECT ext2.show_trgm('ab');
SET search_path = public, ext2;
SELECT id FROM q WHERE s % 'apple';
SELECT show_trgm('ab');
RESET search_path;
SELECT indexdef FROM pg_indexes WHERE indexname = 'q_s';
DROP TABLE q;
DROP EXTENSION pg_trgm;
DROP SCHEMA ext2;
