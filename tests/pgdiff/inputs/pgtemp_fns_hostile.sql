--
-- N-R9 (docs/extensions-partitions-review.md): functions and procedures in
-- pg_temp (X1), hostile.
--

-- Made, called only qualified, never found unqualified.
CREATE FUNCTION pg_temp.f(x int) RETURNS int LANGUAGE sql AS 'SELECT x + 1';
SELECT pg_temp.f(1);
SELECT f(1);
SET search_path = pg_temp, public;
SELECT f(1);
SELECT pg_temp.f(2);
RESET search_path;
CREATE FUNCTION f(x int) RETURNS int LANGUAGE sql AS 'SELECT x + 100';
SELECT f(1), pg_temp.f(1);
SET search_path = pg_temp, public;
SELECT f(1);
RESET search_path;
SELECT nspname = 'public' FROM pg_proc p JOIN pg_namespace n ON n.oid = p.pronamespace WHERE proname = 'f' ORDER BY 1;
SELECT nspname ~ '^pg_temp_' FROM pg_proc p JOIN pg_namespace n ON n.oid = p.pronamespace WHERE proname = 'f' ORDER BY 1;
SELECT pg_function_is_visible('pg_temp.f(int)'::regprocedure), pg_function_is_visible('public.f(int)'::regprocedure);
SELECT 'pg_temp.f'::regproc IS NOT NULL;
SELECT to_regproc('pg_temp.f') IS NOT NULL, to_regproc('f')::text;
SELECT 'pg_temp.f(int)'::regprocedure::text ~ '^pg_temp_[0-9]+\.f\(integer\)$';
SELECT proname, pronargs FROM pg_proc WHERE oid = 'pg_temp.f(int)'::regprocedure;

-- Overloads, replacement, rename, schema changes.
CREATE FUNCTION pg_temp.f(x text) RETURNS text LANGUAGE sql AS 'SELECT x || ''!''';
SELECT pg_temp.f('a'), pg_temp.f(3);
CREATE OR REPLACE FUNCTION pg_temp.f(x int) RETURNS int LANGUAGE sql AS 'SELECT x * 10';
SELECT pg_temp.f(3);
CREATE OR REPLACE FUNCTION pg_temp.f(x int) RETURNS text LANGUAGE sql AS 'SELECT x::text';
CREATE FUNCTION pg_temp.f(x int) RETURNS int LANGUAGE sql AS 'SELECT 0';
ALTER FUNCTION pg_temp.f(text) RENAME TO g;
SELECT pg_temp.g('b');
ALTER FUNCTION pg_temp.g(text) RENAME TO f;
ALTER FUNCTION pg_temp.f(int) RENAME TO f;
ALTER FUNCTION pg_temp.f(text) SET SCHEMA public;
ALTER FUNCTION public.f(int) SET SCHEMA pg_temp;
ALTER FUNCTION pg_temp.f(int) IMMUTABLE;
SELECT provolatile FROM pg_proc WHERE oid = 'pg_temp.f(int)'::regprocedure;
COMMENT ON FUNCTION pg_temp.f(int) IS 'temp f';
SELECT obj_description('pg_temp.f(int)'::regprocedure, 'pg_proc');
ALTER FUNCTION pg_temp.f(int) OWNER TO CURRENT_USER;
DROP FUNCTION pg_temp.f(text);
DROP FUNCTION pg_temp.f(text);
DROP FUNCTION IF EXISTS pg_temp.f(text);
DROP FUNCTION IF EXISTS nosuchschema.f(int);
DROP FUNCTION f(text);

-- Procedures, PL/pgSQL, triggers, aggregates.
CREATE PROCEDURE pg_temp.p(INOUT x int) LANGUAGE plpgsql AS $$ BEGIN x := x * 2; END $$;
CALL pg_temp.p(4);
CALL p(4);
CREATE FUNCTION pg_temp.pl(n int) RETURNS SETOF int LANGUAGE plpgsql AS $$ BEGIN FOR i IN 1..n LOOP RETURN NEXT i; END LOOP; END $$;
SELECT * FROM pg_temp.pl(3);
SELECT pg_temp.pl(2);
CREATE FUNCTION pg_temp.rec(n int) RETURNS int LANGUAGE plpgsql AS $$ BEGIN IF n <= 0 THEN RETURN 0; END IF; RETURN n + pg_temp.rec(n - 1); END $$;
SELECT pg_temp.rec(10);
CREATE FUNCTION pg_temp.trg() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN NEW.v := NEW.v || '*'; RETURN NEW; END $$;
CREATE TEMP TABLE tt (v text);
CREATE TRIGGER tt_b BEFORE INSERT ON tt FOR EACH ROW EXECUTE FUNCTION pg_temp.trg();
INSERT INTO tt VALUES ('a');
SELECT * FROM tt;
CREATE TABLE perm (v text);
CREATE TRIGGER perm_b BEFORE INSERT ON perm FOR EACH ROW EXECUTE FUNCTION pg_temp.trg();
INSERT INTO perm VALUES ('p');
SELECT * FROM perm;
DROP FUNCTION pg_temp.trg();
DROP FUNCTION pg_temp.trg() CASCADE;
INSERT INTO perm VALUES ('q');
SELECT * FROM perm ORDER BY v;
CREATE AGGREGATE pg_temp.mysum(int) (sfunc = int4pl, stype = int);
SELECT pg_temp.mysum(x) FROM generate_series(1, 4) x;

-- Views, defaults, checks, generated columns using them.
CREATE VIEW v1 AS SELECT pg_temp.f(1) AS a;
SELECT * FROM v1;
SELECT relpersistence FROM pg_class WHERE relname = 'v1';
CREATE TEMP VIEW v2 AS SELECT pg_temp.f(2) AS a;
CREATE TABLE d1 (a int DEFAULT pg_temp.f(5));
INSERT INTO d1 DEFAULT VALUES;
SELECT * FROM d1;
CREATE TEMP TABLE d2 (a int CHECK (pg_temp.f(a) > 0));
INSERT INTO d2 VALUES (1);
INSERT INTO d2 VALUES (-5);
DROP FUNCTION pg_temp.f(int);
DROP FUNCTION pg_temp.f(int) CASCADE;
SELECT count(*) FROM pg_class WHERE relname IN ('v1', 'v2');

-- Transactions: a function made and rolled back, dropped and rolled back.
BEGIN;
CREATE FUNCTION pg_temp.t1() RETURNS int LANGUAGE sql AS 'SELECT 1';
SELECT pg_temp.t1();
ROLLBACK;
SELECT pg_temp.t1();
CREATE FUNCTION pg_temp.t2() RETURNS int LANGUAGE sql AS 'SELECT 2';
BEGIN;
DROP FUNCTION pg_temp.t2();
ROLLBACK;
SELECT pg_temp.t2();
BEGIN;
CREATE FUNCTION pg_temp.t3() RETURNS int LANGUAGE sql AS 'SELECT 3';
SAVEPOINT s;
DROP FUNCTION pg_temp.t3();
ROLLBACK TO s;
SELECT pg_temp.t3();
COMMIT;
SELECT pg_temp.t3();
DISCARD TEMP;
SELECT pg_temp.t3();
SELECT count(*) FROM pg_proc p JOIN pg_namespace n ON n.oid = p.pronamespace WHERE nspname ~ '^pg_temp_';

-- Odd names and places.
CREATE FUNCTION pg_temp."Odd Name"() RETURNS int LANGUAGE sql AS 'SELECT 7';
SELECT pg_temp."Odd Name"();
CREATE FUNCTION pg_temp_999.x() RETURNS int LANGUAGE sql AS 'SELECT 1';
CREATE FUNCTION pg_toast.x() RETURNS int LANGUAGE sql AS 'SELECT 1';
CREATE FUNCTION pg_temp.ff() RETURNS int LANGUAGE sql AS 'SELECT 1';
SELECT pg_temp.ff();
CREATE OPERATOR pg_temp.=== (leftarg = int, rightarg = int, function = int4eq);
SELECT 1 OPERATOR(pg_temp.===) 1;
SELECT 1 === 1;
DROP OPERATOR pg_temp.=== (int, int);
DROP TABLE perm, d1;
DROP VIEW IF EXISTS v1;
