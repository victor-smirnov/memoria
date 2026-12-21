-- A statement prepared before its table's first large value, run after the
-- commit that made the table's large-value table (it read the moved value
-- with no table to read it from).
CREATE TABLE g (id text PRIMARY KEY, et text NOT NULL, ei text NOT NULL, code text NOT NULL,
                detail jsonb NOT NULL DEFAULT '{}');
CREATE UNIQUE INDEX g_k ON g (et, ei, code);
PREPARE q(text, text) AS SELECT id, length(detail::text) FROM g WHERE et = $1 AND ei = $2 ORDER BY id;
PREPARE u(text) AS UPDATE g SET code = code || '!' WHERE id = $1 RETURNING id, length(detail::text);
PREPARE d(text) AS DELETE FROM g WHERE id = $1 RETURNING id, length(detail::text);
EXECUTE q('a', 'b');
INSERT INTO g VALUES ('1', 'a', 'b', 'c', jsonb_build_object('x', repeat('x', 20000)));
EXECUTE q('a', 'b');
EXECUTE u('1');
EXECUTE q('a', 'b');
BEGIN;
INSERT INTO g VALUES ('2', 'a', 'b', 'd', jsonb_build_object('x', repeat('y', 30000)));
EXECUTE q('a', 'b');
COMMIT;
EXECUTE d('1');
EXECUTE q('a', 'b');

-- A table with no key, a text column.
CREATE TABLE h (a text, b int);
PREPARE hq AS SELECT length(a), b FROM h ORDER BY b;
EXECUTE hq;
BEGIN;
INSERT INTO h VALUES (repeat('z', 50000), 1);
COMMIT;
EXECUTE hq;
INSERT INTO h VALUES (repeat('w', 40000), 2);
EXECUTE hq;
DEALLOCATE ALL;
DROP TABLE g, h;
