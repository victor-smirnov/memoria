-- COPY's FORMAT binary (F58 C3, docs/sql-copy-design.md): a round trip through
-- the client's files, the header's and the tuples' errors, the options.
CREATE TABLE cb (a int2, b int4, c int8, d float4, e float8, f bool, g text, h varchar(3), i char(2), j bytea,
                 k date, l time, m timestamp, n timestamptz, o interval, p numeric, q jsonb, r json, s int[], t text[], u oid);
INSERT INTO cb VALUES
  (1, -2, 3000000000, 1.5, -2.25, true, 'tëxt', 'ab', 'x', '\x00ff', '2026-12-11', '10:11:12.5', '2026-12-11 10:11:12',
   '2026-12-11 10:11:12+00', '1 year 2 days 3 hours', 123.4500, '{"k": [1, 2]}', '[1, 2]', ARRAY[1, NULL, 3], ARRAY['a', 'b c'], 7),
  (2, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL),
  (3, 0, 0, 'NaN', '-Infinity', false, '', '', '', '', 'infinity', '00:00', '-infinity', 'infinity', '-1 mon', 'NaN', 'null', '"s"', '{}', '{}', 0);
\copy cb to 'cb.bin' (format binary)
CREATE TABLE cb2 (a int2, b int4, c int8, d float4, e float8, f bool, g text, h varchar(3), i char(2), j bytea,
                  k date, l time, m timestamp, n timestamptz, o interval, p numeric, q jsonb, r json, s int[], t text[], u oid);
\copy cb2 from 'cb.bin' (format binary)
SELECT * FROM cb2 ORDER BY a;
SELECT count(*) FROM cb2 JOIN cb USING (a) WHERE cb2::text = cb::text;
\copy (SELECT a, g FROM cb WHERE a <> 2) to 'two.bin' with binary
CREATE TABLE ct (a int, g text DEFAULT 'dflt', z int DEFAULT 9);
\copy ct (a, g) from 'two.bin' (format binary)
SELECT * FROM ct ORDER BY a;
\copy ct (a, g) from 'two.bin' (format binary) WHERE a > 1
SELECT * FROM ct ORDER BY a;
-- A column narrower than the data: the column in CONTEXT, no value.
CREATE TABLE cn (a int2, g varchar(1));
\copy cn from 'two.bin' (format binary)
-- Another type than the file's: int8 bytes for an int4 column.
CREATE TABLE cw (a int8, g text);
\copy cw from 'two.bin' (format binary)
CREATE TABLE cx (a int4, g text);
\copy cx from 'two.bin' (format binary)
CREATE TABLE c1 (a int2);
\copy c1 from 'two.bin' (format binary)
-- The header's errors and the tuples': files cut or changed.
\! printf 'PGCOPZ\n\377\r\n\0' > bad.bin
\copy c1 from 'bad.bin' (format binary)
\! head -c 11 two.bin > cut1.bin
\copy c1 from 'cut1.bin' (format binary)
\! head -c 15 two.bin > cut2.bin
\copy c1 from 'cut2.bin' (format binary)
\! head -c 11 two.bin > oids.bin; printf '\0\1\0\0\0\0\0\0' >> oids.bin
\copy c1 from 'oids.bin' (format binary)
\! head -c 11 two.bin > crit.bin; printf '\0\2\0\0\0\0\0\0' >> crit.bin
\copy c1 from 'crit.bin' (format binary)
\! head -c 11 two.bin > ext.bin; printf '\0\0\0\0\0\0\0\4ab' >> ext.bin
\copy c1 from 'ext.bin' (format binary)
\! head -c 11 two.bin > ext2.bin; printf '\0\0\0\0\0\0\0\2ab\377\377' >> ext2.bin
\copy c1 from 'ext2.bin' (format binary)
\! head -c 25 two.bin > cut3.bin
\copy ct (a, g) from 'cut3.bin' (format binary)
\! head -c 30 two.bin > cut4.bin
\copy ct (a, g) from 'cut4.bin' (format binary)
\! cp two.bin tail.bin; printf 'x' >> tail.bin
\copy ct (a, g) from 'tail.bin' (format binary)
\! head -c 19 two.bin > nf.bin; printf '\0\1\377\377\377\376' >> nf.bin
\copy c1 from 'nf.bin' (format binary)
\! head -c 19 two.bin > short.bin; printf '\0\1\0\0\0\1\0\377\377' >> short.bin
\copy c1 from 'short.bin' (format binary)
\! head -c 19 two.bin > empty.bin
\copy c1 from 'empty.bin' (format binary)
SELECT count(*) FROM c1;
-- The options binary refuses.
COPY cb TO STDOUT (FORMAT binary, DELIMITER ',');
COPY cb TO STDOUT (FORMAT binary, NULL 'x');
COPY cb TO STDOUT (FORMAT binary, HEADER);
COPY cb FROM STDIN (FORMAT binary, DEFAULT 'd');
COPY cb FROM STDIN (FORMAT binary, ON_ERROR ignore);
COPY cb TO STDOUT (FORMAT binary, FORCE_QUOTE *);
COPY cb FROM STDIN (FORMAT binary, FORCE_NULL (g));
COPY cb FROM STDIN (FORMAT binary);
not a binary stream
\.
SELECT 'done';
