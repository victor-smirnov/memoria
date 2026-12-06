-- A SQL database for datascope's sql_* relations (CMakeLists.txt, datascope.sql_database):
-- a clustered table, a heap with an index and NULLs, a large value, a view, an ALTER.
CREATE TABLE kv(id integer PRIMARY KEY, name text NOT NULL, price numeric(10, 2), ok boolean);
INSERT INTO kv VALUES (1, 'one', 1.50, true), (2, 'two "quoted"', NULL, false), (3, 'tab	and
newline', 3.25, NULL);
CREATE TABLE log(at date, msg text, n float8);
CREATE INDEX log_at ON log(at);
INSERT INTO log VALUES ('2026-12-05', 'start', 0.5), (NULL, NULL, NULL), ('2026-12-06', 'stop', 'Infinity');
CREATE VIEW kv_ok AS SELECT id FROM kv WHERE ok;
ALTER TABLE log ADD COLUMN tag text DEFAULT 'x';
CREATE TABLE docs(id integer PRIMARY KEY, body text);
INSERT INTO docs VALUES (1, repeat('abc', 10000));
