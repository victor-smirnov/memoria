-- R2: pg_trgm's operator classes named with the extension's schema, as a
-- migration that does not know the search path names them (format('%I.gin_trgm_ops')).
CREATE SCHEMA ext;
CREATE EXTENSION pg_trgm SCHEMA ext;
CREATE TABLE c (id int PRIMARY KEY, name text, dba varchar(40));
INSERT INTO c SELECT n, 'Acme Funding ' || n, 'acme' || (n % 7) FROM generate_series(1, 50) n;
CREATE INDEX c_name_trgm ON c USING gin (name ext.gin_trgm_ops);
CREATE INDEX c_dba_trgm ON c USING gist (dba ext.gist_trgm_ops);
CREATE INDEX c_bad1 ON c USING gin (name public.gin_trgm_ops);
CREATE INDEX c_bad2 ON c USING gist (dba public.gist_trgm_ops);
CREATE INDEX c_bad3 ON c USING gin (name ext.gist_trgm_ops);
CREATE INDEX c_bad4 ON c USING gin (name nosuch.gin_trgm_ops);
CREATE INDEX c_bad5 ON c USING gin (id ext.gin_trgm_ops);
SELECT indexname FROM pg_indexes WHERE tablename = 'c' ORDER BY 1;
SET enable_seqscan = off;
SELECT count(*) FROM c WHERE name ILIKE '%funding 1%';
SELECT count(*) FROM c WHERE dba LIKE '%me3';
-- The extension's schema found from the catalog, as the CRM's migration does.
DROP INDEX c_name_trgm;
DO $$
DECLARE s text;
BEGIN
  SELECT n.nspname INTO s FROM pg_extension e JOIN pg_namespace n ON n.oid = e.extnamespace WHERE e.extname = 'pg_trgm';
  EXECUTE format('CREATE INDEX c_name_trgm2 ON c USING GIN (name %I.gin_trgm_ops)', s);
END $$;
SELECT count(*) FROM c WHERE name ILIKE '%funding 2%';
-- In the public schema.
DROP TABLE c;
DROP EXTENSION pg_trgm;
CREATE EXTENSION pg_trgm SCHEMA public;
CREATE TABLE d (id int PRIMARY KEY, name text);
INSERT INTO d SELECT n, 'Beta Capital ' || n FROM generate_series(1, 30) n;
CREATE INDEX d_name_trgm ON d USING gin (name public.gin_trgm_ops);
CREATE INDEX d_bad ON d USING gin (name ext.gin_trgm_ops);
SELECT indexname, indexdef FROM pg_indexes WHERE tablename = 'd' ORDER BY 1;
SELECT count(*) FROM d WHERE name ILIKE '%capital 2%';
