-- FTS3b (docs/sql-fts-extensions-design.md): the templates synonym,
-- thesaurus, ispell (PostgreSQL 19.0's dict_synonym.c, dict_thesaurus.c,
-- dict_ispell.c, spell.c, regis.c) on PostgreSQL's sample files.

-- synonym
CREATE TEXT SEARCH DICTIONARY syn (TEMPLATE = synonym, SYNONYMS = synonym_sample);
SELECT ts_lexize('syn', 'postgres'), ts_lexize('syn', 'Postgresql'), ts_lexize('syn', 'indices'), ts_lexize('syn', 'none');
SELECT ts_lexize('syn', 'ind'), ts_lexize('syn', 'gogle'), ts_lexize('syn', 'Gogle');
ALTER TEXT SEARCH DICTIONARY syn (CaseSensitive = true);
SELECT ts_lexize('syn', 'Gogle'), ts_lexize('syn', 'gogle');
ALTER TEXT SEARCH DICTIONARY syn (CaseSensitive = 0);
SELECT dictinitoption FROM pg_ts_dict WHERE dictname = 'syn';
SELECT ts_lexize('syn', 'Gogle');
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = synonym);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = synonym, SYNONYMS = nosuchfile);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = synonym, SYNONYMS = synonym_sample, foo = 1);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = synonym, SYNONYMS = 'a/b');
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = synonym, SYNONYMS = synonym_sample, casesensitive = maybe);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = synonym, SYNONYMS = synonym_sample, SYNONYMS = synonym_sample);
CREATE TEXT SEARCH CONFIGURATION syn_cfg (COPY = english);
ALTER TEXT SEARCH CONFIGURATION syn_cfg ALTER MAPPING FOR asciiword WITH syn, english_stem;
SELECT to_tsvector('syn_cfg', 'Postgres uses indices and gogle'), to_tsquery('syn_cfg', 'postgres & indices');
SELECT to_tsvector('syn_cfg', 'Postgres') @@ to_tsquery('syn_cfg', 'pgsql');

-- thesaurus
CREATE TEXT SEARCH DICTIONARY my_stem (TEMPLATE = snowball, language = english);
CREATE TEXT SEARCH DICTIONARY thes (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = my_stem);
CREATE TEXT SEARCH CONFIGURATION thes_cfg (COPY = english);
ALTER TEXT SEARCH CONFIGURATION thes_cfg ALTER MAPPING FOR asciiword, asciihword, hword_asciipart WITH thes, english_stem;
SELECT to_tsvector('thes_cfg', 'one postgres one two one two three one');
SELECT to_tsvector('thes_cfg', 'Supernovae star is very new star and usually called supernovae (abbreviation SN)');
SELECT to_tsquery('thes_cfg', 'supernovae & stars');
SELECT plainto_tsquery('thes_cfg', 'booking the tickets');
ALTER TEXT SEARCH DICTIONARY my_stem (language = english, stopwords = english);
SELECT to_tsvector('thes_cfg', 'one postgres one two one two three one');
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = thesaurus, DictFile = thesaurus_sample);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = thesaurus, Dictionary = my_stem);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = nosuch);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = nosch.my_stem);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = 'a..b');
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = pg_catalog.simple);
CREATE TEXT SEARCH DICTIONARY thes2 (TEMPLATE = thesaurus, DictFile = thesaurus_sample, Dictionary = "my_stem");
DROP TEXT SEARCH DICTIONARY thes2;
SELECT ts_lexize('thes', 'one');

-- ispell and hunspell
CREATE TEXT SEARCH DICTIONARY isp (TEMPLATE = ispell, DictFile = ispell_sample, AffFile = ispell_sample, StopWords = english);
SELECT ts_lexize('isp', 'skies'), ts_lexize('isp', 'bookings'), ts_lexize('isp', 'the'), ts_lexize('isp', 'footballklubber');
CREATE TEXT SEARCH DICTIONARY hun (TEMPLATE = ispell, DictFile = ispell_sample, AffFile = hunspell_sample);
SELECT ts_lexize('hun', 'skies'), ts_lexize('hun', 'unbook'), ts_lexize('hun', 'booking');
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = ispell, DictFile = ispell_sample);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = ispell, AffFile = ispell_sample);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = ispell, DictFile = nosuch, AffFile = ispell_sample);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = ispell, DictFile = ispell_sample, AffFile = nosuch);
CREATE TEXT SEARCH DICTIONARY bad (TEMPLATE = ispell, DictFile = ispell_sample, AffFile = ispell_sample, bar = 2);
CREATE TEXT SEARCH CONFIGURATION isp_cfg (COPY = english);
ALTER TEXT SEARCH CONFIGURATION isp_cfg ALTER MAPPING FOR asciiword WITH isp, english_stem;
SELECT to_tsvector('isp_cfg', 'Booking the skies of footballklubber'), to_tsquery('isp_cfg', 'footballklubber');
SELECT * FROM ts_debug('isp_cfg', 'bookings skies');

-- the templates' rows
SELECT tmplname, tmplinit, tmpllexize FROM pg_ts_template ORDER BY oid;
SELECT dictname, dicttemplate::regproc IS NULL, dictinitoption FROM pg_ts_dict WHERE oid >= 16384 ORDER BY dictname;

-- the thesaurus's subdictionary by its name: dropped, made again
DROP TEXT SEARCH DICTIONARY my_stem;
SELECT to_tsvector('thes_cfg', 'one two stars');
SELECT ts_lexize('thes', 'one');
CREATE TEXT SEARCH DICTIONARY my_stem (TEMPLATE = simple);
SELECT to_tsvector('thes_cfg', 'one postgres one two one two three one stars');

DROP TEXT SEARCH CONFIGURATION syn_cfg, thes_cfg, isp_cfg;
DROP TEXT SEARCH DICTIONARY syn, thes, isp, hun, my_stem;
