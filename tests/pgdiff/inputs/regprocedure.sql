-- regprocedure and to_regprocedure (docs/sql-pg-gaps-design.md, G17): a
-- function by its name and input argument types, shown as format_procedure
-- shows it. A Prisma CRM's test setup reads to_regprocedure.
CREATE SCHEMA rp;
CREATE FUNCTION rp.f(a int, b text[]) RETURNS int LANGUAGE sql AS 'SELECT a';
CREATE FUNCTION rp.f(a int) RETURNS int LANGUAGE sql AS 'SELECT a';
CREATE FUNCTION g() RETURNS int LANGUAGE sql AS 'SELECT 1';
CREATE FUNCTION "Mixed"(x "numeric", y varchar(5), z timestamptz) RETURNS int LANGUAGE sql AS 'SELECT 1';
CREATE FUNCTION h(VARIADIC xs int[]) RETURNS int LANGUAGE sql AS 'SELECT 1';
CREATE FUNCTION o(a int, OUT b int, INOUT c text) LANGUAGE sql AS 'SELECT 1, ''x''';
SELECT 'rp.f(int, text[])'::regprocedure, 'rp.f(integer)'::regprocedure, 'g()'::regprocedure;
SELECT '"Mixed"(numeric, character varying, timestamp with time zone)'::regprocedure;
SELECT 'h(int[])'::regprocedure, 'o(int, text)'::regprocedure;
SELECT ' g ( ) '::regprocedure, 'G()'::regprocedure;
SELECT to_regprocedure('rp.f(int)'), to_regprocedure('rp.f(bigint)'), to_regprocedure('nope()'), to_regprocedure('rp.f'), to_regprocedure('rp.f(int');
SELECT to_regprocedure('rp.f(nosuchtype)') IS NULL, to_regprocedure('o(int,int,text)') IS NULL;
SELECT to_regprocedure('x.y.z.f()');
SELECT 'rp.f(bigint)'::regprocedure;
SELECT 'nope()'::regprocedure;
SELECT 'rp.f'::regprocedure;
SELECT 'x.y.z.f()'::regprocedure;
SELECT 'rp.f(nosuchtype)'::regprocedure;
SET search_path = rp, public;
SELECT 'f(int)'::regprocedure, 'f(int)'::regprocedure::text, 'f(int)'::regprocedure::oid = 'rp.f(int)'::regprocedure::oid;
RESET search_path;
SELECT 'rp.f(int)'::regprocedure = to_regprocedure('rp.f(integer)'), 'rp.f(int)'::regprocedure::regproc::oid = 'rp.f(int)'::regprocedure::oid;
SELECT 'rp.f(int)'::regprocedure::regproc;
SELECT 'g'::regproc::regprocedure;
SELECT 0::regprocedure, '-'::regprocedure, 99999999::regprocedure;
SELECT pg_typeof('g()'::regprocedure), pg_typeof(to_regprocedure('g()')), pg_typeof(ARRAY['g()'::regprocedure]);
SELECT ARRAY['g()'::regprocedure, 'h(int[])'];
SELECT '{g(),"rp.f(integer)"}'::regprocedure[];
SELECT oid::regprocedure FROM pg_proc WHERE proname IN ('g', 'h') ORDER BY 1;
SELECT 'boolin(cstring)'::regprocedure, 'pg_catalog.int4in(cstring)'::regprocedure::oid;
SELECT 'g()'::regprocedure::oid = 'g'::regproc::oid, 'g()'::regprocedure::int8 > 0;
SELECT typname, typlen, typcategory, typinput::oid, typarray FROM pg_type WHERE typname IN ('regprocedure', '_regprocedure') ORDER BY 1;
SELECT to_regprocedure(p.oid::regprocedure::text) = p.oid FROM pg_proc p WHERE proname IN ('g', 'h', 'Mixed') ORDER BY proname;
DROP SCHEMA rp CASCADE;
DROP FUNCTION g(), "Mixed"(numeric, varchar, timestamptz), h(int[]), o(int, text);
