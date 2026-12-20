-- The database pg_dump_test.py dumps (docs/sql-pg-dump-design.md, 3): an
-- object of each kind pg_dump writes, rows of awkward text.
CREATE TYPE mood AS ENUM ('sad', 'ok', 'happy');
CREATE DOMAIN posint AS integer CHECK (VALUE > 0);
CREATE SCHEMA app;
CREATE TABLE app.dept (
    id integer GENERATED ALWAYS AS IDENTITY PRIMARY KEY,
    name text NOT NULL UNIQUE,
    budget numeric(12,2) DEFAULT 0 CHECK (budget >= 0)
);
CREATE TABLE app.emp (
    id bigserial PRIMARY KEY,
    dept_id integer REFERENCES app.dept(id) ON DELETE CASCADE,
    first text NOT NULL,
    last text NOT NULL,
    full_name text GENERATED ALWAYS AS (first || ' ' || last) STORED,
    m mood DEFAULT 'ok',
    age posint,
    tags text[],
    doc jsonb,
    hired date DEFAULT CURRENT_DATE
);
CREATE INDEX emp_lower_last ON app.emp (lower(last));
CREATE INDEX emp_dept_partial ON app.emp (dept_id) WHERE age > 30;
CREATE UNIQUE INDEX emp_first_last ON app.emp (first, last DESC);
COMMENT ON TABLE app.emp IS 'employees';
COMMENT ON COLUMN app.emp.first IS 'given name';
CREATE FUNCTION app.emp_count(d integer) RETURNS bigint LANGUAGE sql STABLE AS $$ SELECT count(*) FROM app.emp WHERE dept_id = d $$;
COMMENT ON FUNCTION app.emp_count(integer) IS 'count by dept';
CREATE FUNCTION app.sq(x int) RETURNS int LANGUAGE sql IMMUTABLE RETURN x * x;
CREATE FUNCTION app.touch() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.last := upper(NEW.last); RETURN NEW; END $$;
CREATE TRIGGER emp_touch BEFORE INSERT ON app.emp FOR EACH ROW EXECUTE FUNCTION app.touch();
CREATE PROCEDURE app.bump(n int) LANGUAGE plpgsql AS $$ BEGIN PERFORM setval('app.ticket', n); END $$;
CREATE VIEW app.dept_sizes AS SELECT d.name, app.emp_count(d.id) AS n FROM app.dept d;
CREATE SEQUENCE app.ticket START 100 INCREMENT 5;
INSERT INTO app.dept(name, budget) VALUES ('eng', 1000.50), ('ops', 0);
INSERT INTO app.emp(dept_id, first, last, m, age, tags, doc) VALUES
  (1, 'Ada', 'lovelace', 'happy', 36, '{a,b}', '{"k": [1, 2]}'),
  (2, 'Bob', 'o''neil', 'sad', NULL, NULL, NULL),
  (1, 'Tab', E'x\ty\\z', 'ok', 31, '{"x y", NULL}', '"s"');
SELECT pg_catalog.nextval('app.ticket');
CREATE ROLE reader;
GRANT USAGE ON SCHEMA app TO reader;
GRANT SELECT ON app.emp TO reader;
CREATE EXTENSION pg_trgm;
CREATE INDEX emp_last_trgm ON app.emp USING gin (last gin_trgm_ops);
CREATE TYPE app.pair AS (a integer, b text);
CREATE TYPE app.floatrange AS RANGE (subtype = float8);
CREATE TABLE app.shapes (id int PRIMARY KEY, p app.pair, r app.floatrange, moods mood[]);
INSERT INTO app.shapes VALUES (1, ROW(1, 'x'), '[1.5,2.5)', '{sad,happy}');
CREATE MATERIALIZED VIEW app.mv AS SELECT dept_id, count(*) AS n FROM app.emp GROUP BY dept_id;
CREATE TABLE app.events (id int, at date NOT NULL, note text) PARTITION BY RANGE (at);
CREATE TABLE app.events_2026 PARTITION OF app.events FOR VALUES FROM ('2026-01-01') TO ('2027-01-01');
INSERT INTO app.events VALUES (1, '2026-05-01', 'may');
CREATE TABLE app.secret (id int, owner name DEFAULT current_user, v text);
ALTER TABLE app.secret ENABLE ROW LEVEL SECURITY;
CREATE POLICY own ON app.secret USING (owner = current_user);
