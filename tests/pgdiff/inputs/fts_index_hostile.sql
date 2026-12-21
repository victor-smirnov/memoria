--
-- N-R4 (docs/extensions-partitions-review.md): GIN and gist indexes over tsvector
-- and over to_tsvector expressions against scans, hostile.
--

CREATE TABLE d (id int PRIMARY KEY, body text, v tsvector, cfg text);
INSERT INTO d VALUES
  (1, 'The quick brown fox', to_tsvector('english', 'The quick brown fox'), 'english'),
  (2, 'Jumped over the lazy dog', setweight(to_tsvector('english', 'Jumped over the lazy dog'), 'A'), 'english'),
  (3, 'fox fox fox', 'fox:1A,2B,3C'::tsvector, 'simple'),
  (4, '', ''::tsvector, NULL),
  (5, NULL, NULL, NULL),
  (6, 'foxes and dogs running', to_tsvector('english', 'foxes and dogs running'), 'english'),
  (7, 'Ёжик в тумане', to_tsvector('russian', 'Ёжик в тумане'), 'russian'),
  (8, 'apple applesauce application', to_tsvector('simple', 'apple applesauce application'), 'simple'),
  (9, 'a b c d e f g', 'a:1 b:2 c:3 d:4 e:5 f:6 g:7'::tsvector, 'simple'),
  (10, 'no positions here', 'no positions here'::tsvector, 'simple');
CREATE INDEX d_v ON d USING gin (v);
CREATE INDEX d_vg ON d USING gist (v);
CREATE INDEX d_e ON d USING gin (to_tsvector('english', body));
SET enable_seqscan = off;
SELECT id FROM d WHERE v @@ 'fox' ORDER BY id;
SELECT id FROM d WHERE v @@ 'fox:A' ORDER BY id;
SELECT id FROM d WHERE v @@ 'fox:BC' ORDER BY id;
SELECT id FROM d WHERE v @@ 'fox:D' ORDER BY id;
SELECT id FROM d WHERE v @@ 'app:*' ORDER BY id;
SELECT id FROM d WHERE v @@ 'app:*A' ORDER BY id;
SELECT id FROM d WHERE v @@ '!fox' ORDER BY id;
SELECT id FROM d WHERE v @@ '!fox & !dog' ORDER BY id;
SELECT id FROM d WHERE v @@ 'fox | !dog' ORDER BY id;
SELECT id FROM d WHERE v @@ '!!fox' ORDER BY id;
SELECT id FROM d WHERE v @@ 'a <-> b' ORDER BY id;
SELECT id FROM d WHERE v @@ 'a <2> c' ORDER BY id;
SELECT id FROM d WHERE v @@ 'a <-> c' ORDER BY id;
SELECT id FROM d WHERE v @@ 'no <-> positions' ORDER BY id;
SELECT id FROM d WHERE v @@ 'a <-> !b' ORDER BY id;
SELECT id FROM d WHERE v @@ '!a <-> b' ORDER BY id;
SELECT id FROM d WHERE v @@ '(a | x) <-> (b | y)' ORDER BY id;
SELECT id FROM d WHERE v @@ ''::tsquery ORDER BY id;
SELECT id FROM d WHERE v @@ NULL::tsquery ORDER BY id;
SELECT id FROM d WHERE v @@ to_tsquery('english', 'the') ORDER BY id;
SELECT id FROM d WHERE v @@ to_tsquery('english', 'foxes & dogs') ORDER BY id;
SELECT id FROM d WHERE v @@ to_tsquery('russian', 'ёжик') ORDER BY id;
SELECT id FROM d WHERE v @@ 'fox' AND id > 2 ORDER BY id;
SELECT id FROM d WHERE v @@ 'fox' OR v @@ 'dog' ORDER BY id;
SELECT id FROM d WHERE NOT (v @@ 'fox') ORDER BY id;
SELECT id FROM d WHERE v @@@ 'fox' ORDER BY id;
SELECT id FROM d WHERE 'fox'::tsquery @@ v ORDER BY id;
SELECT id FROM d WHERE to_tsvector('english', body) @@ to_tsquery('english', 'fox') ORDER BY id;
SELECT id FROM d WHERE to_tsvector('english', body) @@ 'jump' ORDER BY id;
SELECT id FROM d WHERE to_tsvector('english', body) @@ '!fox' ORDER BY id;
SELECT id FROM d WHERE to_tsvector('simple', body) @@ 'fox' ORDER BY id;
SELECT id FROM d WHERE to_tsvector(body) @@ 'fox' ORDER BY id;
SELECT id FROM d WHERE to_tsvector('english'::regconfig, body) @@ 'fox' ORDER BY id;
SELECT id FROM d WHERE to_tsvector(cfg::regconfig, body) @@ 'fox' ORDER BY id;
PREPARE q(tsquery) AS SELECT id FROM d WHERE v @@ $1 ORDER BY id;
EXECUTE q('fox');
EXECUTE q('!fox');
EXECUTE q('');
EXECUTE q(NULL);
DEALLOCATE q;

-- Changes: updates of the column and of the expression's input, deletes, a rollback.
BEGIN;
UPDATE d SET v = 'zebra:1'::tsvector, body = 'zebra crossing' WHERE id = 1;
INSERT INTO d VALUES (11, 'zebra', 'zebra'::tsvector, NULL);
SELECT id FROM d WHERE v @@ 'zebra' ORDER BY id;
SELECT id FROM d WHERE to_tsvector('english', body) @@ 'zebra' ORDER BY id;
DELETE FROM d WHERE id = 11;
SELECT id FROM d WHERE v @@ 'zebra' ORDER BY id;
ROLLBACK;
SELECT id FROM d WHERE v @@ 'zebra | fox' ORDER BY id;
UPDATE d SET v = NULL WHERE id = 3;
SELECT id FROM d WHERE v @@ 'fox' ORDER BY id;
UPDATE d SET v = 'fox:1A,2B,3C'::tsvector WHERE id = 3;

-- Index definitions: immutability, configurations, wrong types and options.
CREATE INDEX ON d USING gin (to_tsvector(body));
CREATE INDEX ON d USING gin (to_tsvector(cfg::regconfig, body));
CREATE INDEX ON d USING gin (to_tsvector('no_such', body));
CREATE INDEX ON d USING gin (body);
CREATE INDEX ON d USING gin (v tsvector_ops);
CREATE INDEX ON d USING gin (v jsonb_ops);
CREATE INDEX ON d USING gin (v gin_trgm_ops);
CREATE INDEX ON d USING gist (v tsvector_ops (siglen = 0));
CREATE INDEX ON d USING gist (v tsvector_ops (siglen = 2025));
CREATE INDEX d_vs ON d USING gist (v tsvector_ops (siglen = 100));
CREATE INDEX ON d USING gin (v, body);
CREATE UNIQUE INDEX ON d USING gin (v);
CREATE INDEX ON d USING gin (v DESC);
CREATE INDEX ON d USING gin (v ASC);
CREATE INDEX ON d USING gist (v NULLS FIRST);
CREATE INDEX ON d USING gin (to_tsvector('english', body) DESC NULLS LAST);
CREATE INDEX ON d USING gin (setweight(to_tsvector('english', body), 'A'));
CREATE INDEX ON d USING gin ((to_tsvector('english', body) || to_tsvector('simple', coalesce(cfg, ''))));
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'd' ORDER BY indexname;
SELECT id FROM d WHERE setweight(to_tsvector('english', body), 'A') @@ 'fox:A' ORDER BY id;
SELECT id FROM d WHERE (to_tsvector('english', body) || to_tsvector('simple', coalesce(cfg, ''))) @@ 'russian' ORDER BY id;
ALTER TABLE d ALTER COLUMN body TYPE varchar(200);
SELECT id FROM d WHERE to_tsvector('english', body) @@ 'fox' ORDER BY id;
ALTER TABLE d DROP COLUMN cfg;
SELECT indexname FROM pg_indexes WHERE tablename = 'd' ORDER BY indexname;
ALTER TABLE d DROP COLUMN body;
SELECT indexname FROM pg_indexes WHERE tablename = 'd' ORDER BY indexname;
SELECT id FROM d WHERE v @@ 'fox' ORDER BY id;
REINDEX TABLE d;
SELECT id FROM d WHERE v @@ 'fox' ORDER BY id;
TRUNCATE d;
SELECT id FROM d WHERE v @@ 'fox' ORDER BY id;
RESET enable_seqscan;
DROP TABLE d;

-- A tsquery column with gist tsquery_ops.
CREATE TABLE q (id int, k tsquery);
INSERT INTO q VALUES (1, 'a & b'), (2, 'a'), (3, 'a | c'), (4, NULL), (5, '!a');
CREATE INDEX q_k ON q USING gist (k);
SET enable_seqscan = off;
SELECT id FROM q WHERE k @> 'a' ORDER BY id;
SELECT id FROM q WHERE k <@ 'a & b & c' ORDER BY id;
SELECT id FROM q WHERE k @> 'a & b' ORDER BY id;
SELECT id FROM q WHERE k <@ ''::tsquery ORDER BY id;
RESET enable_seqscan;
DROP TABLE q;
