-- pgdiff: locale C.UTF-8
-- FTS2 (docs/sql-fts-extensions-design.md): the parser and the dictionaries
-- in a C.UTF-8 database: Unicode's letters and case (lower in dictionaries).
SHOW default_text_search_config;
SELECT to_tsvector('russian', 'Съешь же ещё этих мягких французских булок, да выпей чаю');
SELECT to_tsvector('german', 'Die Häuser und GROSSE Straßen');
SELECT to_tsvector('greek', 'Οι μεγάλες ΠΌΛΕΙΣ');
SELECT to_tsvector('simple', 'Привет МИР 123 Ёлка');
SELECT to_tsvector('english', 'café naïve résumé');
SELECT to_tsvector('arabic', 'الكتاب المكتبة');
SELECT to_tsvector('english', 'Hello-Мир привет-world 東京タワー');
SELECT to_tsquery('russian', 'Булки & !Чай');
SELECT plainto_tsquery('german', 'Die GROSSEN Häuser');
SELECT websearch_to_tsquery('russian', '"мягкие булки" -чай');
SELECT ts_lexize('russian_stem', 'Булок'), ts_lexize('simple', 'ЁЛКА');
SELECT to_tsvector('russian', 'Булки') @@ to_tsquery('russian', 'булка');
SELECT 'Москва столица' @@ 'москва';
