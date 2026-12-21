-- hashtext and hashtextextended: PostgreSQL's values (hash_bytes, lookup3),
-- so an advisory lock of hashtext('name') is the same key as another
-- program's. Every tail length (0 to 11 bytes) and whole 12-byte blocks.
SELECT n, hashtext(repeat('a', n)), hashtext(left('The quick brown fox jumps over the lazy dog', n)) FROM generate_series(0, 40) n;
SELECT hashtext('payments-credit:42'), hashtext('fcs-statements:cm123abc'), hashtext('Ключ'), hashtext(NULL);
SELECT n, hashtextextended(repeat('z', n), 0), hashtextextended(repeat('z', n), 1), hashtextextended(repeat('z', n), -1) FROM generate_series(0, 26) n;
SELECT hashtextextended('mcaboard.migrate', 0), hashtextextended('x', 4294967296), hashtextextended(NULL, 0), hashtextextended('x', NULL);
SELECT pg_typeof(hashtext('a')), pg_typeof(hashtextextended('a', 0));
SELECT hashtext(x) FROM (VALUES ('a'::varchar), ('b')) v(x);
BEGIN;
SELECT pg_advisory_xact_lock(hashtext('test:sql'));
SELECT pg_try_advisory_xact_lock(hashtext('test:sql'));
COMMIT;
