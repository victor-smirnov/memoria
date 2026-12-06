-- The functions and syntax V0 added (docs/sql-testing-plan.md): COLLATE,
-- E'' strings, generate_series of timestamps, pg_size_pretty, tableoid,
-- the catalog's functions psql calls, errors' DETAIL.
SELECT 'b' COLLATE "C" < 'a', 'x' COLLATE pg_catalog.default, 'y' COLLATE "POSIX" AS y;
SELECT 'x' COLLATE "de_DE";
SELECT 1 COLLATE "C";
SELECT E'a\tb' AS t, E'\x41\101é\U0001F600' AS u, E'it''s', E'it\'s', E'\\', length(E'\n'), E'\q';
SELECT count(*), min(x), max(x) FROM generate_series('2026-01-01'::timestamp, '2026-01-02'::timestamp, interval '6 hours') x;
SELECT x FROM generate_series('2026-01-31'::timestamp, '2026-04-30'::timestamp, '1 month') x;
SELECT pg_typeof(generate_series('2026-01-01'::date, '2026-01-02'::date, '1 day'));
SELECT generate_series('2026-01-03'::timestamptz, '2026-01-01'::timestamptz, '-1 day');
SELECT generate_series('2026-01-01'::timestamp, '2026-01-02'::timestamp, '0 days');
SELECT pg_size_pretty(0::bigint), pg_size_pretty(10239::bigint), pg_size_pretty(10240::bigint), pg_size_pretty(20971519::bigint),
       pg_size_pretty(20971520::bigint), pg_size_pretty(-10240::bigint), pg_size_pretty(9223372036854775807::bigint);
SELECT pg_get_userbyid(10) = current_user, pg_get_userbyid(6171), pg_get_userbyid(12345);
SELECT pg_encoding_to_char(6), pg_encoding_to_char(0);
CREATE TABLE tt(id int PRIMARY KEY, v text NOT NULL, n int CHECK (n > 0));
INSERT INTO tt VALUES (1, 'a', 1);
SELECT tableoid::regclass, id FROM tt;
SELECT t.tableoid = 'tt'::regclass FROM tt t;
INSERT INTO tt VALUES (1, 'b', 2);
INSERT INTO tt VALUES (2, NULL, 2);
INSERT INTO tt VALUES (3, 'c', -1);
UPDATE tt SET n = 0;
SELECT pg_table_is_visible('tt'::regclass), pg_function_is_visible(0), pg_operator_is_visible(0);
CREATE VIEW tv AS SELECT id FROM tt;
SELECT pg_get_viewdef('tv'::regclass) IS NOT NULL;
SELECT conname, contype FROM pg_constraint WHERE conrelid = 'tt'::regclass ORDER BY conname;
