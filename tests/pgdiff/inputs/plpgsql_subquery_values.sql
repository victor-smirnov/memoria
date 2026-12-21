-- A PL/pgSQL expression whose value is a subquery's (ARRAY(SELECT ...) of many
-- rows, a scalar subquery's text): the value outlives the expression's run (it
-- pointed into the subquery cache's freed pool: wrong values, a crash).
CREATE FUNCTION lw_norm(v text) RETURNS text AS $$ SELECT nullif(lower(btrim(v)), '') $$ LANGUAGE sql IMMUTABLE;
DO $$ DECLARE a int[]; BEGIN a := ARRAY(SELECT g FROM generate_series(1, 3) g); RAISE NOTICE '%', a; END $$;
DO $$ DECLARE d text[] := ARRAY['X.com', ' y.com ']; a text[]; BEGIN a := ARRAY(SELECT lw_norm(x) FROM unnest(d) x); RAISE NOTICE '%', a; END $$;
DO $$ DECLARE a int[]; BEGIN SELECT ARRAY(SELECT g FROM generate_series(1, 3) g) INTO a; RAISE NOTICE '%', a; END $$;
DO $$ BEGIN RAISE NOTICE '%', ARRAY(SELECT g FROM generate_series(1, 3) g); END $$;
DO $$ DECLARE a int[]; BEGIN a := ARRAY(VALUES (1), (2)); RAISE NOTICE '%', a; END $$;
DO $$ DECLARE a int[]; BEGIN a := (SELECT array_agg(g) FROM generate_series(1, 3) g); RAISE NOTICE '%', a; END $$;
DO $$ DECLARE a text; BEGIN a := (SELECT string_agg(g::text, ',') || repeat('x', 200) FROM generate_series(1, 3) g); RAISE NOTICE '%', left(a, 20); END $$;
DO $$ DECLARE a text[]; i int; BEGIN FOR i IN 1..50 LOOP a := ARRAY(SELECT repeat(chr(64 + g), i) FROM generate_series(1, 5) g); END LOOP; RAISE NOTICE '%', length(array_to_string(a, '')); END $$;
CREATE TABLE iso (id int, email text, domains text[] DEFAULT ARRAY[]::text[]);
CREATE FUNCTION f() RETURNS trigger AS $$
DECLARE a text[]; b text[];
BEGIN
  a := ARRAY(SELECT lw_norm(x) FROM unnest(NEW.domains) x);
  b := ARRAY[lw_norm(NEW.email)];
  RAISE NOTICE 'a=% b=%', a, b;
  RETURN NEW;
END $$ LANGUAGE plpgsql;
CREATE TRIGGER t AFTER INSERT ON iso FOR EACH ROW EXECUTE FUNCTION f();
INSERT INTO iso VALUES (1, ' A@B.com ', ARRAY['X.com', 'y.com']), (2, 'q@w.e', DEFAULT), (3, NULL, NULL);
DROP TABLE iso;
DROP FUNCTION f(), lw_norm(text);
