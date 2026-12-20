-- FTS4 (docs/sql-fts-extensions-design.md): GIN and GiST indexes of tsvector
-- and tsquery, built as an inverted index; an index on to_tsvector(...).
-- The results are compared, not the plans.

CREATE TABLE docs (id int PRIMARY KEY, body text, title varchar, v tsvector);
INSERT INTO docs SELECT g, 'item ' || g || ' ' || (ARRAY['red foxes jumped', 'blue dogs ran', 'green frogs sat', 'amber cats slept'])[g % 4 + 1],
    't' || (g % 50), NULL FROM generate_series(1, 2000) g;
UPDATE docs SET v = to_tsvector('english', body);
CREATE INDEX docs_v ON docs USING gin (v);
CREATE INDEX docs_body ON docs USING gin (to_tsvector('english', body));
CREATE INDEX docs_tb ON docs USING gin (to_tsvector('simple', coalesce(title, '') || ' ' || body));

-- reads: and, or, not, phrase, prefix, weights, empty
SELECT count(*) FROM docs WHERE v @@ 'fox & 1234';
SELECT count(*) FROM docs WHERE v @@ 'fox | frog';
SELECT count(*) FROM docs WHERE v @@ '!fox';
SELECT count(*) FROM docs WHERE v @@ 'fox & !12:*';
SELECT count(*) FROM docs WHERE v @@ 'fox | !dog';
SELECT count(*) FROM docs WHERE v @@ 'item <-> 17';
SELECT count(*) FROM docs WHERE v @@ 'jump:* & 1:*';
SELECT count(*) FROM docs WHERE v @@ 'fox:A';
SELECT count(*) FROM docs WHERE v @@ '';
SELECT count(*) FROM docs WHERE 'cat & sleep'::tsquery @@ v;
SELECT count(*) FROM docs WHERE v @@@ 'dog & ran';
SELECT id FROM docs WHERE v @@ to_tsquery('english', 'frogs & 1001') ORDER BY id;
SELECT count(*) FROM docs WHERE to_tsvector('english', body) @@ to_tsquery('english', 'jumping & foxes');
SELECT count(*) FROM docs WHERE to_tsvector('english', body) @@ 'cat:* & !1:*';
SELECT count(*) FROM docs WHERE to_tsvector('english'::regconfig, body) @@ plainto_tsquery('english', 'the green frog');
SELECT count(*) FROM docs WHERE to_tsvector('simple', coalesce(title, '') || ' ' || body) @@ 't7 & blue';
SELECT count(*) FROM docs WHERE to_tsvector('simple', body) @@ 'blue';

-- the indexes kept by writes
INSERT INTO docs VALUES (3000, 'a fox and a frog', 'zz', to_tsvector('english', 'a fox and a frog'));
UPDATE docs SET body = 'no animals here', v = to_tsvector('english', 'no animals here') WHERE id = 4;
DELETE FROM docs WHERE id = 8;
UPDATE docs SET title = 'renamed' WHERE id = 12;
SELECT count(*) FROM docs WHERE v @@ 'fox & frog';
SELECT count(*) FROM docs WHERE to_tsvector('english', body) @@ 'anim:*';
SELECT count(*) FROM docs WHERE to_tsvector('simple', coalesce(title, '') || ' ' || body) @@ 'renamed';
SELECT count(*) FROM docs WHERE to_tsvector('english', body) @@ 'dog';

-- the catalog
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'docs' ORDER BY 1;
SELECT c.relname, a.amname FROM pg_class c JOIN pg_am a ON a.oid = c.relam WHERE c.relname LIKE 'docs_%' ORDER BY 1;
SELECT opcname, amname, opcintype::regtype, opcdefault FROM pg_opclass o JOIN pg_am a ON a.oid = o.opcmethod
    WHERE opcname IN ('tsvector_ops', 'tsquery_ops') AND amname IN ('gin', 'gist') ORDER BY 1, 2;

-- GiST: built as GIN, its siglen
CREATE INDEX docs_g ON docs USING gist (v);
CREATE INDEX docs_g2 ON docs USING gist (v tsvector_ops (siglen = 16));
CREATE INDEX docs_bad ON docs USING gist (v tsvector_ops (siglen = 0));
CREATE INDEX docs_bad ON docs USING gist (v tsvector_ops (siglen = 2025));
CREATE INDEX docs_bad ON docs USING gist (v tsvector_ops (foo = 1));
CREATE INDEX docs_bad ON docs USING gist (v tsvector_ops (siglen = 1, siglen = 2));
CREATE INDEX docs_bad ON docs USING gin (v tsvector_ops (siglen = 1));
DROP INDEX docs_v;
SELECT count(*) FROM docs WHERE v @@ 'fox | frog';
SELECT count(*) FROM docs WHERE v @@ 'jump:* & 1:*';
SELECT indexdef FROM pg_indexes WHERE indexname IN ('docs_g', 'docs_g2') ORDER BY 1;

-- tsquery_ops (GiST's)
CREATE TABLE queries (k tsquery);
INSERT INTO queries VALUES ('a & b'), ('a'), ('c | d'), ('a <-> b'), ('!a'), ('b:*');
CREATE INDEX queries_k ON queries USING gist (k);
SELECT k FROM queries WHERE k @> 'a' ORDER BY k::text;
SELECT k FROM queries WHERE k <@ 'a & b & c' ORDER BY k::text;
SELECT k FROM queries WHERE 'a & b & c' @> k ORDER BY k::text;
SELECT k FROM queries WHERE 'a' <@ k ORDER BY k::text;

-- refusals
CREATE INDEX q_bad ON queries USING gin (k);
CREATE INDEX q_bad ON queries USING gin (k tsquery_ops);
CREATE INDEX d_bad ON docs USING gin (to_tsvector(body));
CREATE INDEX d_bad ON docs USING gin (body);
CREATE INDEX d_bad ON docs USING gin (v tsquery_ops);
CREATE UNIQUE INDEX d_bad ON docs USING gin (v);
CREATE INDEX d_bad ON docs USING gin (v, body);
