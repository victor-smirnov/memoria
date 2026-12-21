-- G5 (docs/sql-pg-gaps-design.md): uuid, an error's object fields (F14), CONTEXT and HINT (F59).
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid, '{A0EEBC99-9C0B4EF8-BB6D6BB9-BD380A11}'::uuid,
       'a0eebc999c0b4ef8bb6d6bb9bd380a11'::uuid, 'a0ee-bc99-9c0b-4ef8-bb6d-6bb9-bd38-0a11'::uuid;
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a1'::uuid;
SELECT ' a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid;
SELECT 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11}'::uuid;
SELECT 'a0eebc9-99c0b-4ef8-bb6d-6bb9bd380a11'::uuid;
SELECT uuid_extract_version(gen_random_uuid()), uuid_extract_version(uuidv4()), uuid_extract_version(uuidv7()),
       length(gen_random_uuid()::text);
SELECT gen_random_uuid() = gen_random_uuid(), uuidv7() < uuidv7();
SELECT uuid_extract_timestamp('017f22e2-79b0-7cc3-98c4-dc0c0c07398f');
SELECT uuid_extract_timestamp('C232AB00-9414-11EC-B3C8-9F6BDECED846');
SELECT uuid_extract_timestamp(gen_random_uuid());
SELECT uuid_extract_version('11111111-1111-5111-8111-111111111111'), uuid_extract_version('11111111-1111-5111-c111-111111111111');
SELECT abs(extract(epoch from uuid_extract_timestamp(uuidv7(interval '1 day')) - now()) - 86400) < 5;
SELECT uuid_extract_timestamp(uuidv7(interval '-30 years')) < now() - interval '29 years';
CREATE TABLE u (id uuid PRIMARY KEY DEFAULT gen_random_uuid(), n int);
INSERT INTO u (n) VALUES (1), (2);
SELECT count(DISTINCT id), count(*) FROM u;
INSERT INTO u VALUES ('11111111-1111-1111-1111-111111111111', 3), ('01111111-1111-1111-1111-111111111111', 4);
SELECT n FROM u WHERE id = '11111111-1111-1111-1111-111111111111';
SELECT n, id FROM u WHERE n > 2 ORDER BY id;
SELECT max(id), min(id) FROM u WHERE n > 2;
INSERT INTO u VALUES ('11111111-1111-1111-1111-111111111111', 5);
SELECT '11111111-1111-1111-1111-111111111111'::uuid < '21111111-1111-1111-1111-111111111111'::uuid,
       ARRAY['11111111-1111-1111-1111-111111111111'::uuid], '{11111111-1111-1111-1111-111111111111}'::uuid[];
SELECT pg_typeof(gen_random_uuid()), 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::uuid::text, 'a0eebc99-9c0b-4ef8-bb6d-6bb9bd380a11'::text::uuid;
SELECT 1::uuid;
SELECT typname, typlen, typcategory, typbyval FROM pg_type WHERE typname IN ('uuid', '_uuid') ORDER BY 1;
CREATE TABLE g (a int, u uuid GENERATED ALWAYS AS (gen_random_uuid()) STORED);
-- F14 through PL/pgSQL's GET STACKED DIAGNOSTICS
CREATE TABLE p (id int PRIMARY KEY, v int NOT NULL CHECK (v > 0));
CREATE TABLE c (pid int REFERENCES p);
CREATE DOMAIN pos AS int CONSTRAINT pos_check CHECK (VALUE > 0) NOT NULL;
CREATE FUNCTION diag(q text) RETURNS text LANGUAGE plpgsql AS $$
DECLARE s text; t text; c text; n text; d text; st text;
BEGIN
  EXECUTE q;
  RETURN 'ok';
EXCEPTION WHEN OTHERS THEN
  GET STACKED DIAGNOSTICS st = RETURNED_SQLSTATE, s = SCHEMA_NAME, t = TABLE_NAME, c = COLUMN_NAME, n = CONSTRAINT_NAME,
                          d = PG_DATATYPE_NAME;
  RETURN format('%s s=%s t=%s c=%s n=%s d=%s', st, s, t, c, n, d);
END $$;
INSERT INTO p VALUES (1, 1);
SELECT diag('INSERT INTO p VALUES (1, 2)');
SELECT diag('INSERT INTO p VALUES (2, NULL)');
SELECT diag('INSERT INTO p VALUES (2, 0)');
SELECT diag('INSERT INTO c VALUES (5)');
INSERT INTO c VALUES (1);
SELECT diag('DELETE FROM p');
SELECT diag('SELECT 0::pos');
SELECT diag('SELECT NULL::pos');
SELECT diag('SELECT 1/0');
SELECT diag('ALTER TABLE c ALTER pid SET NOT NULL');
CREATE TABLE n (a int);
INSERT INTO n VALUES (NULL);
SELECT diag('ALTER TABLE n ALTER a SET NOT NULL');
SELECT diag('ALTER TABLE n ADD CHECK (a > 0)');
CREATE TABLE dup (a int);
INSERT INTO dup VALUES (1), (1);
SELECT diag('CREATE UNIQUE INDEX ON dup (a)');
SELECT diag('ALTER TABLE dup ADD CONSTRAINT dup_a UNIQUE (a)');
SELECT diag('ALTER TABLE n ALTER a TYPE pos');
-- F59: CONTEXT and HINT
SELECT nosuchfn(1);
SELECT length(1, 2, 3);
SELECT abs('a', 'b');
CREATE FUNCTION f(int) RETURNS int LANGUAGE sql AS $$ SELECT 1 / $1 $$;
SELECT f(0);
CREATE FUNCTION g2(int) RETURNS int LANGUAGE sql AS $$ SELECT f($1) + 1 $$;
SELECT g2(0);
DROP FUNCTION diag(text), f(int), g2(int);
DROP TABLE u, c, p, n, dup;
DROP DOMAIN pos;
