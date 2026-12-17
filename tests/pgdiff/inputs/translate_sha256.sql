-- translate (character by character, UTF-8; a shorter `to` deletes; a repeated
-- character of `from` takes its first place) and sha256(bytea).
SELECT translate('12345', '143', 'ax'), translate('abcabc', 'aa', 'xy'), translate('hello', '', 'x'), translate('', 'a', 'b');
SELECT translate('Привет, мир', 'ПрМ', 'pR'), translate('naïve café', 'ïé', 'ie'), translate('a-b_c d', '-_ ', '');
SELECT translate(NULL, 'a', 'b'), translate('a', NULL, 'b'), translate('a', 'a', NULL);
SELECT translate(lower('ACME, Inc.'), '.,-''', ''), pg_typeof(translate('a', 'b', 'c'));
SELECT translate(x, 'aeiou', 'AEIOU') FROM (VALUES ('banana'::varchar), ('kiwi')) v(x) ORDER BY 1;
SELECT translate(1234, '1', 'x');
SELECT sha256(''::bytea), sha256('abc'::bytea), sha256('abc'), sha256('\x00ff'::bytea), sha256(NULL::bytea);
SELECT encode(sha256(convert_to('payload', 'UTF8')), 'hex'), length(sha256(repeat('x', 1000)::bytea)), pg_typeof(sha256(''::bytea));
SELECT sha256('abc'::text);
