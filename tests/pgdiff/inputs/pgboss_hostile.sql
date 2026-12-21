--
-- N-R8 (docs/extensions-partitions-review.md): pg-boss's features (PB1-PB5),
-- hostile.
--

-- PB1: column definition lists, json(b)_to_record(set), record SRFs.
SELECT * FROM json_to_record('{"a": 1, "b": "x", "c": [1,2], "d": {"e": 1}}') AS r(a int, b text, c int[], d jsonb, z text);
SELECT * FROM jsonb_to_record('{"a": "1.5"}') AS r(a int);
SELECT * FROM jsonb_to_record('{"a": "x"}') AS r(a int);
SELECT * FROM jsonb_to_record('{"a": 99999999999}') AS r(a int);
SELECT * FROM json_to_record('{"a": null, "A": 2}') AS r(a int, "A" int);
SELECT * FROM json_to_record('[1,2]') AS r(a int);
SELECT * FROM json_to_record('null') AS r(a int);
SELECT * FROM json_to_record(NULL) AS r(a int);
SELECT * FROM json_to_record('{"a": {"b": 1}}') AS r(a text);
SELECT * FROM json_to_record('{"a": [1, [2]]}') AS r(a int[]);
SELECT * FROM json_to_record('{"a": "{1,2}"}') AS r(a int[]);
SELECT * FROM json_to_record('{"a": {"x": 1, "y": "q"}}') AS r(a jsonb, b json);
SELECT * FROM json_to_recordset('[{"a": 1}, {"b": 2}, {"a": 3, "b": "y"}]') AS r(a int, b text);
SELECT * FROM jsonb_to_recordset('[{"a": 1}, 2]') AS r(a int);
SELECT * FROM jsonb_to_recordset('{"a": 1}') AS r(a int);
SELECT * FROM json_to_recordset('[]') AS r(a int);
SELECT * FROM json_to_record('{"a": 1}');
SELECT * FROM json_to_record('{"a": 1}') AS r;
SELECT * FROM json_to_record('{"a": 1}') AS r(a int, a text);
SELECT * FROM generate_series(1, 2) AS g(x int);
SELECT * FROM json_to_record('{"a": "2026-12-19", "b": "1 day", "c": "t"}') AS r(a date, b interval, c boolean);
SELECT * FROM json_to_record('{"a": "x"}') AS r(a char(3), b varchar(1));
SELECT * FROM json_to_record('{"b": "xyz"}') AS r(b varchar(1));
SELECT r.* FROM (VALUES ('{"a": 5}'::jsonb), ('{"a": 6}')) v(j), jsonb_to_record(v.j) AS r(a int);
SELECT * FROM jsonb_to_record('{"a": 1}') WITH ORDINALITY AS r(a int, n bigint);
CREATE FUNCTION rec() RETURNS SETOF record LANGUAGE sql AS $$ SELECT 1, 'a'::text $$;
SELECT * FROM rec() AS r(x int, y text);
SELECT * FROM rec() AS r(x int);
SELECT * FROM rec() AS r(x text, y text);
SELECT * FROM rec();
DROP FUNCTION rec();
SELECT * FROM jsonb_populate_record(NULL::record, '{"a": 1}');

-- PB2: sha224 / sha256 / sha384 / sha512, digests of bytea.
SELECT sha224(''), sha256('abc'), sha384('\x00'::bytea), sha512(NULL);
SELECT sha256('abc'::text);
SELECT encode(sha224(convert_to('héllo', 'UTF8')), 'hex');
SELECT md5(sha256('x')::text), length(sha512(repeat('a', 100000)::bytea));
SELECT sha256(1);

-- PB3: bit and varbit.
SELECT B'1010', X'1F', B'', '0101'::bit(4), '101'::bit(5), '10101'::bit(3), '101'::varbit(2);
SELECT '12'::bit(2);
SELECT B'1100' & B'1010', B'1100' | B'1010', B'1100' # B'1010', ~B'1100', B'1100' << 1, B'1100' >> 5, B'1100' << -1;
SELECT B'11' & B'101';
SELECT B'101' || B'01', length(B'10101'), bit_length(B'101'), octet_length(B'101010101'), position(B'01' IN B'1101');
SELECT substring(B'110101' FROM 2 FOR 3), overlay(B'1111' PLACING B'00' FROM 2), get_bit(B'1010', 0), set_bit(B'1010', 1, 1);
SELECT get_bit(B'1010', 4);
SELECT bit_count(B'1011011'), 5::bit(8), (-1)::bit(4), B'1111'::int, B'11111111111111111111111111111111111'::int;
SELECT X'F'::bit(8), B'1'::bit(64)::bigint, 255::bit(8)::int, '1'::bit;
SELECT B'101' = B'101', B'101' < B'11', B'0' < B'00', B'10' > B'1';
SELECT bit_and(b), bit_or(b), bit_xor(b) FROM (VALUES (B'1100'), (B'1010')) v(b);
SELECT bit_and(b) FROM (VALUES (B'1100'), (B'10')) v(b);
CREATE TABLE bt (a bit(4), b varbit(6), c bit varying);
INSERT INTO bt VALUES (B'1010', B'1', B'');
INSERT INTO bt VALUES (B'10', B'1', B'');
INSERT INTO bt VALUES (B'1010', B'1111111', B'');
INSERT INTO bt VALUES ('1010', '111111', repeat('1', 1000)::varbit);
SELECT a, b, length(c) FROM bt ORDER BY b;
CREATE INDEX bt_a ON bt (a);
SELECT a FROM bt WHERE a = B'1010';
SELECT format_type(atttypid, atttypmod) FROM pg_attribute WHERE attrelid = 'bt'::regclass AND attnum > 0 ORDER BY attnum;
DROP TABLE bt;

-- PB4: INCLUDE.
CREATE TABLE inc (a int, b text, c int);
CREATE UNIQUE INDEX inc_a ON inc (a) INCLUDE (b, c);
CREATE INDEX inc_bad ON inc (a) INCLUDE (a);
CREATE INDEX inc_bad2 ON inc (a) INCLUDE (lower(b));
CREATE INDEX inc_bad3 ON inc USING gin (b) INCLUDE (a);
CREATE INDEX inc_bad4 ON inc (a) INCLUDE (nope);
CREATE INDEX inc_ok ON inc (a) INCLUDE (b, b);
ALTER TABLE inc ADD CONSTRAINT inc_pk PRIMARY KEY (a) INCLUDE (c);
ALTER TABLE inc ADD CONSTRAINT inc_u UNIQUE (b) INCLUDE (a, c);
INSERT INTO inc VALUES (1, 'x', 1), (2, 'y', 1);
INSERT INTO inc VALUES (1, 'z', 2);
INSERT INTO inc VALUES (3, 'x', 9);
INSERT INTO inc VALUES (3, NULL, 9) ON CONFLICT (a) DO UPDATE SET c = 10 RETURNING *;
INSERT INTO inc VALUES (3, 'q', 9) ON CONFLICT (a) DO UPDATE SET c = excluded.c RETURNING *;
SELECT pg_get_indexdef('inc_a'::regclass), pg_get_constraintdef(oid) FROM pg_constraint WHERE conname = 'inc_pk';
SELECT indnatts, indnkeyatts, indkey FROM pg_index WHERE indexrelid = 'inc_u'::regclass;
ALTER TABLE inc DROP COLUMN c;
SELECT indexrelid::regclass FROM pg_index WHERE indrelid = 'inc'::regclass ORDER BY indexrelid::regclass::text;
ALTER TABLE inc ALTER COLUMN b TYPE varchar(10);
SELECT * FROM inc ORDER BY a;
DROP TABLE inc;

-- PB5: REINDEX, pg_stat views, xid8 / txid functions.
CREATE TABLE ri (a int PRIMARY KEY, b text);
CREATE INDEX ri_b ON ri (b);
INSERT INTO ri SELECT g, 'v' || g FROM generate_series(1, 50) g;
REINDEX INDEX ri_b;
REINDEX TABLE ri;
REINDEX (VERBOSE) TABLE ri;
REINDEX INDEX CONCURRENTLY ri_b;
REINDEX TABLE nonesuch;
REINDEX INDEX ri;
REINDEX TABLE ri_b;
REINDEX SCHEMA public;
REINDEX SCHEMA nonesuch;
REINDEX DATABASE regression;
REINDEX SYSTEM;
REINDEX (TABLESPACE pg_default) TABLE ri;
REINDEX (nonsense) TABLE ri;
BEGIN;
REINDEX TABLE ri;
REINDEX TABLE CONCURRENTLY ri;
ROLLBACK;
SELECT count(*) FROM ri WHERE b = 'v7';
SELECT relname, seq_scan IS NOT NULL, n_live_tup IS NOT NULL FROM pg_stat_user_tables WHERE relname = 'ri';
SELECT indexrelname FROM pg_stat_user_indexes WHERE relname = 'ri' ORDER BY 1;
SELECT count(*) >= 0 FROM pg_stat_all_tables;
SELECT pg_current_xact_id() IS NOT NULL, pg_current_xact_id_if_assigned() IS NULL;
BEGIN;
SELECT pg_current_xact_id_if_assigned() IS NULL;
INSERT INTO ri VALUES (100, 'x');
SELECT pg_current_xact_id_if_assigned() IS NOT NULL, pg_current_xact_id() = pg_current_xact_id_if_assigned();
SELECT pg_xact_status(pg_current_xact_id());
ROLLBACK;
SELECT '42'::xid8, '42'::xid, '18446744073709551615'::xid8, '-1'::xid8;
SELECT '18446744073709551616'::xid8;
SELECT 'x'::xid8;
SELECT '5'::xid8 < '6'::xid8, max(x) FROM (VALUES ('1'::xid8), ('9')) v(x);
SELECT txid_current() IS NOT NULL, txid_current_if_assigned() IS NULL, pg_snapshot_xmin(pg_current_snapshot()) IS NOT NULL;
SELECT pg_xact_status('0'::xid8);
SELECT pg_xact_status('99999999999'::xid8);
DROP TABLE ri;
