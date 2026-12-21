-- FTS3 (docs/sql-fts-extensions-design.md): text search's objects of the
-- database: dictionaries on the templates simple and snowball,
-- configurations, templates and parsers of the built-in functions.

-- dictionaries
CREATE TEXT SEARCH DICTIONARY my_simple (TEMPLATE = pg_catalog.simple, STOPWORDS = english);
CREATE TEXT SEARCH DICTIONARY my_stem (TEMPLATE = snowball, language = english);
CREATE TEXT SEARCH DICTIONARY my_ru (template = snowball, "Language" = russian, StopWords = russian);
SELECT ts_lexize('my_simple', 'The'), ts_lexize('my_simple', 'Foxes'), ts_lexize('my_stem', 'foxes'), ts_lexize('my_ru', 'булками');
SELECT dictname, dictinitoption FROM pg_ts_dict d WHERE dictname LIKE 'my_%' ORDER BY 1;
SELECT d.dictname, t.tmplname FROM pg_ts_dict d JOIN pg_ts_template t ON t.oid = d.dicttemplate WHERE d.dictname LIKE 'my_%' ORDER BY 1;
ALTER TEXT SEARCH DICTIONARY my_simple (STOPWORDS);
SELECT ts_lexize('my_simple', 'The');
ALTER TEXT SEARCH DICTIONARY my_simple (Accept = false);
SELECT ts_lexize('my_simple', 'Foxes'), ts_lexize('my_simple', 'the');
ALTER TEXT SEARCH DICTIONARY my_simple (accept = true, stopwords = 'english');
SELECT dictinitoption FROM pg_ts_dict WHERE dictname = 'my_simple';
SELECT ts_lexize('my_simple', 'the'), ts_lexize('my_simple', 'Foxes');
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = simple, foo = 1);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = simple, accept = maybe);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = simple, stopwords = nosuchfile);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = snowball, language = klingon);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = snowball);
CREATE TEXT SEARCH DICTIONARY bad (foo = 1);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = nosuch);
CREATE TEXT SEARCH DICTIONARY my_simple (TEMPLATE = simple);
ALTER TEXT SEARCH DICTIONARY my_simple (foo = 1);
ALTER TEXT SEARCH DICTIONARY nosuch (foo = 1);

-- configurations
CREATE TEXT SEARCH CONFIGURATION my_cfg (COPY = english);
SELECT to_tsvector('my_cfg', 'The quick brown foxes jumped');
ALTER TEXT SEARCH CONFIGURATION my_cfg ALTER MAPPING FOR asciiword WITH my_simple, english_stem;
SELECT to_tsvector('my_cfg', 'The quick brown foxes jumped');
SELECT t.alias, m.mapseqno, m.mapdict::regdictionary FROM pg_ts_config_map m JOIN ts_token_type('default') t ON t.tokid = m.maptokentype
    WHERE m.mapcfg = 'my_cfg'::regconfig ORDER BY m.maptokentype, 2;
SELECT cfgname, cfgparser FROM pg_ts_config WHERE cfgname = 'my_cfg';
ALTER TEXT SEARCH CONFIGURATION my_cfg ADD MAPPING FOR asciiword WITH simple;
ALTER TEXT SEARCH CONFIGURATION my_cfg ADD MAPPING FOR nosuch WITH simple;
ALTER TEXT SEARCH CONFIGURATION my_cfg ALTER MAPPING FOR asciiword WITH nosuch;
ALTER TEXT SEARCH CONFIGURATION my_cfg DROP MAPPING FOR email;
ALTER TEXT SEARCH CONFIGURATION my_cfg DROP MAPPING FOR email;
ALTER TEXT SEARCH CONFIGURATION my_cfg DROP MAPPING IF EXISTS FOR email, url;
ALTER TEXT SEARCH CONFIGURATION my_cfg ADD MAPPING FOR email WITH simple, simple;
ALTER TEXT SEARCH CONFIGURATION my_cfg ALTER MAPPING REPLACE english_stem WITH my_stem;
ALTER TEXT SEARCH CONFIGURATION my_cfg ALTER MAPPING FOR word, hword REPLACE english_stem WITH simple;
SELECT to_tsvector('my_cfg', 'Running foxes x@y.com Häuser');
SELECT t.alias, m.mapseqno, m.mapdict::regdictionary FROM pg_ts_config_map m JOIN ts_token_type('default') t ON t.tokid = m.maptokentype
    WHERE m.mapcfg = 'my_cfg'::regconfig ORDER BY m.maptokentype, 2;
SELECT * FROM ts_debug('my_cfg', 'The Foxes');
SELECT 'my_cfg'::regconfig, 'public.my_cfg'::regconfig, 'my_stem'::regdictionary;
CREATE TEXT SEARCH CONFIGURATION bad (PARSER = default, COPY = english);
CREATE TEXT SEARCH CONFIGURATION bad (wrong = x);
CREATE TEXT SEARCH CONFIGURATION bad (PARSER = nosuch);
CREATE TEXT SEARCH CONFIGURATION bad (COPY = nosuch);
CREATE TEXT SEARCH CONFIGURATION my_cfg (COPY = english);
CREATE TEXT SEARCH CONFIGURATION empty_cfg (PARSER = default);
SELECT to_tsvector('empty_cfg', 'nothing maps');

-- names, the search path, the default configuration
CREATE SCHEMA ts;
CREATE TEXT SEARCH CONFIGURATION ts.c2 (PARSER = "default");
ALTER TEXT SEARCH CONFIGURATION ts.c2 ADD MAPPING FOR asciiword, word, int WITH simple;
SELECT to_tsvector('ts.c2', 'Hello World 123');
SELECT 'ts.c2'::regconfig;
SELECT 'c2'::regconfig;
SET search_path = ts, public;
SELECT 'c2'::regconfig, 'my_cfg'::regconfig;
RESET search_path;
SET default_text_search_config = 'ts.c2';
SHOW default_text_search_config;
SELECT to_tsvector('Hello again'), get_current_ts_config();
SET default_text_search_config = 'nosuch';
RESET default_text_search_config;

-- rename, schema, comments
ALTER TEXT SEARCH CONFIGURATION ts.c2 RENAME TO c3;
ALTER TEXT SEARCH CONFIGURATION ts.c3 RENAME TO c3;
ALTER TEXT SEARCH CONFIGURATION ts.c3 SET SCHEMA public;
ALTER TEXT SEARCH CONFIGURATION c3 RENAME TO my_cfg;
ALTER TEXT SEARCH CONFIGURATION c3 SET SCHEMA nosuch;
ALTER TEXT SEARCH DICTIONARY my_ru RENAME TO my_russian;
ALTER TEXT SEARCH DICTIONARY my_russian SET SCHEMA ts;
SELECT ts_lexize('ts.my_russian', 'булками');
COMMENT ON TEXT SEARCH CONFIGURATION c3 IS 'a test';
COMMENT ON TEXT SEARCH DICTIONARY ts.my_russian IS 'russian words';
SELECT obj_description('c3'::regconfig, 'pg_ts_config'), obj_description('ts.my_russian'::regdictionary, 'pg_ts_dict');
SELECT obj_description('english'::regconfig, 'pg_ts_config'), obj_description('english_stem'::regdictionary, 'pg_ts_dict');
COMMENT ON TEXT SEARCH CONFIGURATION c3 IS NULL;
SELECT obj_description('c3'::regconfig, 'pg_ts_config');

-- templates and parsers of the built-in functions
CREATE TEXT SEARCH TEMPLATE my_tmpl (LEXIZE = dsimple_lexize, INIT = dsimple_init);
CREATE TEXT SEARCH DICTIONARY d_t (TEMPLATE = my_tmpl, stopwords = english);
SELECT ts_lexize('d_t', 'ABC'), ts_lexize('d_t', 'the');
CREATE TEXT SEARCH TEMPLATE no_init (LEXIZE = dsimple_lexize);
CREATE TEXT SEARCH DICTIONARY d_n (TEMPLATE = no_init);
CREATE TEXT SEARCH DICTIONARY d_n2 (TEMPLATE = no_init, x = 1);
CREATE TEXT SEARCH TEMPLATE bad_t (LEXIZE = nosuch_lexize);
CREATE TEXT SEARCH TEMPLATE bad_t (INIT = dsimple_init);
CREATE TEXT SEARCH TEMPLATE bad_t (LEXIZE = dsimple_lexize, other = x);
SELECT tmplname, tmplinit, tmpllexize FROM pg_ts_template WHERE tmplname IN ('my_tmpl', 'no_init') ORDER BY 1;
CREATE TEXT SEARCH PARSER my_prs (START = prsd_start, GETTOKEN = prsd_nexttoken, END = prsd_end, LEXTYPES = prsd_lextype);
CREATE TEXT SEARCH PARSER bad_p (START = prsd_start, GETTOKEN = prsd_nexttoken, END = prsd_end);
CREATE TEXT SEARCH PARSER bad_p (START = prsd_start);
SELECT prsname, prsstart, prsheadline, prslextype FROM pg_ts_parser ORDER BY oid;
CREATE TEXT SEARCH CONFIGURATION cp (PARSER = my_prs);
ALTER TEXT SEARCH CONFIGURATION cp ADD MAPPING FOR asciiword WITH d_t;
SELECT to_tsvector('cp', 'Some Words and the rest');
SELECT * FROM ts_parse('my_prs', 'a b');

-- drops
DROP TEXT SEARCH DICTIONARY my_stem;
DROP TEXT SEARCH DICTIONARY my_stem CASCADE;
SELECT count(*) FROM pg_ts_config WHERE cfgname = 'my_cfg';
DROP TEXT SEARCH CONFIGURATION english;
DROP TEXT SEARCH DICTIONARY simple;
DROP TEXT SEARCH TEMPLATE snowball;
DROP TEXT SEARCH PARSER "default";
DROP TEXT SEARCH CONFIGURATION IF EXISTS nope;
DROP TEXT SEARCH DICTIONARY IF EXISTS nosch.nope;
DROP TEXT SEARCH CONFIGURATION nope;
DROP TEXT SEARCH TEMPLATE my_tmpl;
DROP TEXT SEARCH TEMPLATE my_tmpl CASCADE;
DROP TEXT SEARCH PARSER my_prs;
DROP TEXT SEARCH PARSER my_prs CASCADE;
DROP SCHEMA ts;
DROP SCHEMA ts CASCADE;
DROP TEXT SEARCH CONFIGURATION c3, empty_cfg;
DROP TEXT SEARCH DICTIONARY my_simple, d_n;
DROP TEXT SEARCH TEMPLATE no_init;
SELECT count(*) FROM pg_ts_dict WHERE oid >= 16384;
SELECT count(*) FROM pg_ts_config WHERE oid >= 16384;

-- an index's expression of a user configuration
CREATE TEXT SEARCH CONFIGURATION idx_cfg (COPY = simple);
CREATE TABLE docs (id int, body text);
INSERT INTO docs VALUES (1, 'red fox'), (2, 'blue dog');
CREATE INDEX docs_ts ON docs USING gin (to_tsvector('idx_cfg', body));
SELECT id FROM docs WHERE to_tsvector('idx_cfg', body) @@ 'fox';
DROP TEXT SEARCH CONFIGURATION idx_cfg;
DROP INDEX docs_ts;
DROP TEXT SEARCH CONFIGURATION idx_cfg;
DROP TABLE docs;

-- owners
CREATE ROLE alice LOGIN;
CREATE ROLE bob LOGIN;
GRANT CREATE ON SCHEMA public TO alice;
SET ROLE alice;
CREATE TEXT SEARCH DICTIONARY ad (TEMPLATE = simple);
CREATE TEXT SEARCH CONFIGURATION ac (COPY = simple);
CREATE TEXT SEARCH TEMPLATE at (lexize = dsimple_lexize);
RESET ROLE;
SELECT dictname, pg_get_userbyid(dictowner) FROM pg_ts_dict WHERE dictname = 'ad';
SELECT cfgname, pg_get_userbyid(cfgowner) FROM pg_ts_config WHERE cfgname = 'ac';
SET ROLE bob;
ALTER TEXT SEARCH DICTIONARY ad (stopwords = english);
DROP TEXT SEARCH CONFIGURATION ac;
ALTER TEXT SEARCH CONFIGURATION ac OWNER TO bob;
RESET ROLE;
ALTER TEXT SEARCH CONFIGURATION ac OWNER TO bob;
SELECT cfgname, pg_get_userbyid(cfgowner) FROM pg_ts_config WHERE cfgname = 'ac';
REASSIGN OWNED BY bob TO alice;
SELECT cfgname, pg_get_userbyid(cfgowner) FROM pg_ts_config WHERE cfgname = 'ac';
DROP OWNED BY alice;
SELECT count(*) FROM pg_ts_config WHERE cfgname = 'ac';
SELECT count(*) FROM pg_ts_dict WHERE dictname = 'ad';
DROP ROLE alice;
DROP ROLE bob;

-- psql's \dF, \dFd, \dFp, \dFt
CREATE TEXT SEARCH DICTIONARY my_d (TEMPLATE = simple, stopwords = english);
CREATE TEXT SEARCH CONFIGURATION my_c (COPY = german);
COMMENT ON TEXT SEARCH CONFIGURATION my_c IS 'mine';
\dF my_*
\dF+ my_c
\dFd my_*
\dFd+ my_d
\dFp
\dFt simple
\dF german
DROP TEXT SEARCH CONFIGURATION my_c;
DROP TEXT SEARCH DICTIONARY my_d;
