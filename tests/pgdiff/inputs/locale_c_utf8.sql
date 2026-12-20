-- pgdiff: locale C.UTF-8
-- L1 (docs/sql-fts-extensions-design.md): a C.UTF-8 database's character
-- classes and case (Unicode's), its order the same as C's.
SELECT datlocprovider, datcollate, datctype, datlocale FROM pg_database WHERE datname = current_database();
SELECT lower('ПРИВЕТ Мир ÀÉÎ'), upper('привет мир àéî straße'), initcap('привет мир-ёжик');
SELECT lower('ПРИВЕТ' COLLATE "C"), upper('привет' COLLATE "C");
SELECT casefold('ПРИВЕТ');
SELECT 'Привет мир' ILIKE '%МИР%', 'Привет' ILIKE 'п%', 'ПРИВЕТ' NOT ILIKE 'привет';
SELECT 'Привет' ~* 'привет', 'ёжик' ~ '^[[:alpha:]]+$', 'ёжик' ~ '^\w+$', 'Ёжик' ~ '^[[:upper:]]';
SELECT regexp_replace('Ёлка и ЁЖИК', 'ё', 'е', 'gi');
SELECT 'б' < 'в', 'я' < 'ё', 'Z' < 'a';
SELECT x FROM unnest(ARRAY['яблоко', 'Арбуз', 'ёж', 'банан', 'Apple', 'apple']) x ORDER BY x;
SELECT x FROM unnest(ARRAY['яблоко', 'Арбуз', 'ёж', 'банан']) x ORDER BY lower(x);
CREATE EXTENSION pg_trgm;
SELECT show_trgm('Привет');
SELECT similarity('привет', 'ПРИВЕТ'), similarity('привет мир', 'привет');
SELECT word_similarity('мир', 'привет мир'), 'привет' % 'привед';
SELECT 'Москва' <-> 'москва', 'Москва' <-> 'Мосвка';
CREATE TABLE cities (id int, name text);
INSERT INTO cities VALUES (1, 'Москва'), (2, 'Санкт-Петербург'), (3, 'Новосибирск'), (4, 'Екатеринбург'), (5, 'Казань');
SELECT id, name FROM cities WHERE name % 'москва' ORDER BY id;
SELECT id, name FROM cities WHERE name ILIKE '%бург' ORDER BY id;
SELECT name FROM cities ORDER BY name <-> 'Новосибирк', id LIMIT 2;
SELECT upper(name) FROM cities ORDER BY id;
DROP TABLE cities;
DROP EXTENSION pg_trgm;
