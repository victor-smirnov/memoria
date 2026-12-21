-- Infinite dates and timestamps (docs/sql-engine-design.md, 6.5; V4 of
-- docs/sql-testing-plan.md).
SELECT 'infinity'::date, '-infinity'::date, '+infinity'::timestamp, '-infinity'::timestamptz;
SELECT 'infinity'::date > '5874897-12-31'::date, '-infinity'::timestamp < '4713-01-01 BC'::timestamp;
SELECT x FROM (VALUES ('infinity'::date), ('2000-01-01'), ('-infinity'), (NULL)) t(x) ORDER BY x;
SELECT 'infinity'::date + 1, '-infinity'::date - 7, 'infinity'::timestamp + interval '1 day', '-infinity'::timestamptz - interval '1 year';
SELECT '-infinity'::date::timestamp, 'infinity'::date::timestamptz, 'infinity'::timestamp::date, '-infinity'::timestamptz::timestamp;
SELECT 'infinity'::timestamp::time;
SELECT 'infinity'::timestamp(2), '-infinity'::timestamptz(0);
SELECT 'infinity'::date + time '10:00';
SELECT date_part('year', 'infinity'::date), date_part('epoch', '-infinity'::timestamp), date_part('day', 'infinity'::timestamptz);
SELECT extract(day from 'infinity'::timestamp);
SELECT date_part('foo', 'infinity'::timestamp);
SELECT date_trunc('day', '-infinity'::timestamptz), date_trunc('month', 'infinity'::timestamp);
SELECT to_timestamp('infinity'::float8), to_timestamp('-infinity'::float8);
SELECT to_timestamp('NaN'::float8);
SELECT 'infinity'::date - '2000-01-01'::date;
SELECT age('infinity'::timestamp, '2000-01-01');
SELECT * FROM generate_series('2000-01-01'::timestamp, 'infinity', interval '1 day') LIMIT 1;
SELECT '{infinity,-infinity,2000-01-01}'::date[], ARRAY['infinity'::timestamp];
SELECT '0001-12-31 +00:00:00 BC'::date, '2000-01-01 10:00:00+01:30:15'::timestamptz;
CREATE TABLE inf(d date, t timestamp, z timestamptz);
INSERT INTO inf VALUES ('infinity', '-infinity', 'infinity'), ('2000-01-01', '2000-01-01', '2000-01-01');
SELECT * FROM inf WHERE d > '3000-01-01' OR t < '1000-01-01';
SELECT min(d), max(t), max(z) FROM inf;
SELECT '0001-12-31 BC -05'::date, '0001-12-31 BC +00:00:00'::date, '2000-01-01 10:00 AD +01'::timestamptz, '4713-01-01 00:00 BC +00'::timestamptz;
