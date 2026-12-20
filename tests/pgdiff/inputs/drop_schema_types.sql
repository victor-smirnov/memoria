-- DROP SCHEMA ... CASCADE of a schema with user types: they go with it (an
-- enum, a domain, a composite, a range), and a column or a domain of another
-- schema over one goes too. pg-boss installs its job_state enum in a schema
-- of its own; a test drops that schema, then DROP OWNED BY its role.
CREATE SCHEMA ts;
CREATE TYPE ts.e AS ENUM ('a', 'b');
CREATE DOMAIN ts.d AS int CHECK (VALUE > 0);
CREATE TYPE ts.c AS (x int, y text);
CREATE TYPE ts.r AS RANGE (subtype = int4);
CREATE TABLE ts.t (k ts.e, v ts.d);
DROP SCHEMA ts;
DROP SCHEMA ts CASCADE;
SELECT typname FROM pg_type WHERE typname IN ('e', '_e', 'd', 'c', '_c', 'r', 'rmultirange') ORDER BY 1;
-- A schema of types only.
CREATE SCHEMA ts;
CREATE TYPE ts.e AS ENUM ('a');
DROP SCHEMA ts;
DROP SCHEMA ts CASCADE;
SELECT count(*) FROM pg_type WHERE typname IN ('e', '_e');
-- A column of another schema's table of one, a domain over one.
CREATE SCHEMA ts;
CREATE TYPE ts.e AS ENUM ('a', 'b');
CREATE TABLE tout (id int, k ts.e);
CREATE DOMAIN dout AS ts.e;
INSERT INTO tout VALUES (1, 'a');
DROP SCHEMA ts CASCADE;
SELECT * FROM tout;
SELECT count(*) FROM pg_type WHERE typname IN ('e', 'dout');
DROP TABLE tout;
-- The role that owned them owns nothing more: DROP OWNED BY, DROP ROLE.
CREATE ROLE ts_owner;
CREATE SCHEMA ts AUTHORIZATION ts_owner;
SET ROLE ts_owner;
CREATE TYPE ts.job_state AS ENUM ('created', 'active', 'completed');
CREATE TABLE ts.job (id int, state ts.job_state);
RESET ROLE;
DROP SCHEMA ts CASCADE;
DROP OWNED BY ts_owner CASCADE;
DROP ROLE ts_owner;
