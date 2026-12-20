-- FTS2b (docs/sql-fts-extensions-design.md): ts_headline, ts_debug, ts_parse,
-- ts_token_type, ts_stat, the triggers, the json forms.

-- ts_token_type, ts_parse: by name, OID, qualified name; unknown ones
SELECT count(*) FROM ts_token_type('default');
SELECT * FROM ts_token_type('pg_catalog.default') WHERE tokid IN (1, 12, 23);
SELECT * FROM ts_token_type(3722) WHERE tokid = 3;
SELECT * FROM ts_token_type('nosuch');
SELECT * FROM ts_token_type(1);
SELECT ts_token_type('default') LIMIT 2;
SELECT * FROM ts_parse('default', 'Hello, world! 3.14 foo@bar.com http://x.org/a?b=1 2026-12-17');
SELECT * FROM ts_parse(3722, '');
SELECT * FROM ts_parse('default', NULL);
SELECT t.tokid, p.token FROM ts_parse('default', 'a-b c') AS p JOIN ts_token_type('default') AS t USING (tokid) ORDER BY 2;

-- ts_debug: configurations, the current one, an unmapped token
SELECT * FROM ts_debug('english', 'The Quick brown foxes-jumped 12 times');
SELECT * FROM ts_debug('simple', 'a,  b');
SELECT alias, token, lexemes FROM ts_debug('Running fast');
SET default_text_search_config = 'pg_catalog.russian';
SELECT alias, token, dictionary, lexemes FROM ts_debug('Бегущие собаки и dogs');
RESET default_text_search_config;
SELECT * FROM ts_debug('nosuch', 'x');
SELECT (ts_debug('english', 'cats')).lexemes;

-- ts_headline: options, configurations, the json forms
SELECT ts_headline('english', 'The quick brown fox jumps over the lazy dog', to_tsquery('english', 'fox & dog'));
SELECT ts_headline('The quick brown fox jumps over the lazy dog', to_tsquery('fox'), 'StartSel=[, StopSel=], MaxWords=4, MinWords=2');
SELECT ts_headline('english', 'one two three four five six seven eight nine ten', to_tsquery('english', 'three | nine'),
                   'MaxFragments=2, MaxWords=3, MinWords=1, FragmentDelimiter=" ... "');
SELECT ts_headline('english', 'a fox, a dog', to_tsquery('english', 'fox'), 'HighlightAll=true');
SELECT ts_headline('english', 'fox', to_tsquery('english', 'fox'), 'MinWords=5, MaxWords=2');
SELECT ts_headline('english', 'fox', to_tsquery('english', 'fox'), 'ShortWord=-1');
SELECT ts_headline('english', 'fox', to_tsquery('english', 'fox'), 'Nosuch=1');
SELECT ts_headline('simple', NULL::text, to_tsquery('fox'));
SELECT ts_headline('english', '{"a": "The Fat Rats", "b": ["cats", 1, {"c": "rat"}]}'::jsonb, to_tsquery('english', 'rat'));
SELECT ts_headline('english', '{"a":"The Fat Rats","b":["cats",1]}'::json, to_tsquery('english', 'rat'), 'StartSel=<, StopSel=>');
SELECT ts_headline('{"a": "fox"}'::jsonb, to_tsquery('fox'));
SELECT ts_headline('{"a": "fox"}'::json, to_tsquery('fox'), 'StartSel=*');

-- to_tsvector and the json forms of it
SELECT to_tsvector('english', '{"a": "The Fat Rats", "b": [1, "cats", true], "k": null}'::json);
SELECT to_tsvector('{"a": "The Fat Rats"}'::jsonb);
SELECT jsonb_to_tsvector('english', '{"a": "The Fat Rats", "b": [1, "cats", true]}'::jsonb, '["all"]');
SELECT jsonb_to_tsvector('english', '{"a": "The Fat Rats", "b": [1, "cats", true]}'::jsonb, '["key", "numeric"]');
SELECT json_to_tsvector('{"a": "x", "b": 2, "c": false}'::json, '"boolean"');
SELECT json_to_tsvector('simple', '{"a": "x"}'::json, '"string"');
SELECT jsonb_to_tsvector('{"a": "x"}'::jsonb, '{"a": 1}');
SELECT jsonb_to_tsvector('{"a": "x"}'::jsonb, '["foo"]');
SELECT jsonb_to_tsvector('{"a": "x"}'::jsonb, '[1]');
SELECT jsonb_to_tsvector('{"a": "x"}'::jsonb, 'null');
SELECT jsonb_to_tsvector('{"a": "x"}'::jsonb, '[]');

-- ts_stat: weights, errors, ordered by word
CREATE TABLE docs (id int, t tsvector);
INSERT INTO docs VALUES (1, 'a:1A b:2 c:3B'), (2, 'b:1,2C c d:4D'), (3, NULL), (4, 'e');
SELECT * FROM ts_stat('SELECT t FROM docs') ORDER BY word;
SELECT * FROM ts_stat('SELECT t FROM docs', 'ab') ORDER BY word;
SELECT * FROM ts_stat('SELECT t FROM docs', 'Cd') ORDER BY word;
SELECT * FROM ts_stat('SELECT t FROM docs WHERE id > 1') ORDER BY ndoc DESC, word;
SELECT * FROM ts_stat('SELECT id FROM docs');
SELECT * FROM ts_stat('SELECT t, t FROM docs');
SELECT * FROM ts_stat('SELECT nosuch FROM docs');
SELECT * FROM ts_stat(NULL);

-- the triggers
CREATE TABLE notes (id int, title text, body varchar, cfg oid, tsv tsvector);
CREATE TRIGGER notes_tsv BEFORE INSERT OR UPDATE ON notes FOR EACH ROW
    EXECUTE FUNCTION tsvector_update_trigger(tsv, 'pg_catalog.english', title, body);
INSERT INTO notes (id, title, body) VALUES (1, 'Running dogs', 'and the cats'), (2, NULL, 'only body'), (3, NULL, NULL);
SELECT id, tsv FROM notes ORDER BY id;
UPDATE notes SET tsv = 'x' WHERE id = 1;
SELECT id, tsv FROM notes ORDER BY id;
UPDATE notes SET body = 'new bodies' WHERE id = 1;
SELECT id, tsv FROM notes ORDER BY id;
SELECT tgname, tgfoid::regproc, tgnargs FROM pg_trigger WHERE tgname = 'notes_tsv';
SELECT pg_get_triggerdef(oid) FROM pg_trigger WHERE tgname = 'notes_tsv';
DROP TRIGGER notes_tsv ON notes;
CREATE TRIGGER notes_cfg BEFORE INSERT ON notes FOR EACH ROW
    EXECUTE FUNCTION tsvector_update_trigger_column(tsv, cfg, title);
INSERT INTO notes (id, title, cfg) VALUES (4, 'The Running', 3748);
SELECT id, tsv FROM notes WHERE id = 4;
INSERT INTO notes (id, title) VALUES (5, 'x');
DROP TRIGGER notes_cfg ON notes;
CREATE TRIGGER bad1 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(tsv, 'english', title);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad1 ON notes;
CREATE TRIGGER bad2 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(nosuch, 'pg_catalog.english', title);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad2 ON notes;
CREATE TRIGGER bad3 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(title, 'pg_catalog.english', body);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad3 ON notes;
CREATE TRIGGER bad4 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(tsv, 'pg_catalog.english', id);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad4 ON notes;
CREATE TRIGGER bad5 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(tsv, 'pg_catalog.nosuch', title);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad5 ON notes;
CREATE TRIGGER bad6 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(tsv, 'pg_catalog.english');
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad6 ON notes;
CREATE TRIGGER bad7 AFTER INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(tsv, 'pg_catalog.english', title);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad7 ON notes;
CREATE TRIGGER bad8 BEFORE INSERT ON notes FOR EACH STATEMENT EXECUTE FUNCTION tsvector_update_trigger(tsv, 'pg_catalog.english', title);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad8 ON notes;
CREATE TRIGGER bad9 BEFORE DELETE ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger(tsv, 'pg_catalog.english', title);
DELETE FROM notes WHERE id = 5;
DROP TRIGGER bad9 ON notes;
CREATE TRIGGER bad10 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION tsvector_update_trigger_column(tsv, title, title);
INSERT INTO notes (id, title) VALUES (6, 'x');
DROP TRIGGER bad10 ON notes;
CREATE TRIGGER bad11 BEFORE INSERT ON notes FOR EACH ROW EXECUTE FUNCTION public.tsvector_update_trigger(tsv, 'pg_catalog.english', title);
