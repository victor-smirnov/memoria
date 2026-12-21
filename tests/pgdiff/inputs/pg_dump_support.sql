-- What pg_dump reads of the catalog (docs/sql-pg-dump-design.md), unit by
-- unit against PostgreSQL.

-- int2vector and oidvector: their text, subscripts from 0, casts.
SELECT '1 2'::int2vector, ('1 2'::int2vector)[0], ('1 2'::int2vector)[1], ('1 2'::int2vector)[2];
SELECT array_lower('1  2 3'::int2vector, 1), array_upper('1 2 3'::int2vector, 1), array_length('7'::int2vector, 1);
SELECT '1 2'::int2vector::int2[], ''::oidvector, '23 25'::oidvector, '23 25'::oidvector::oid[];
SELECT pg_typeof('1'::int2vector), pg_typeof(''::oidvector), format_type(22, NULL), format_type(30, NULL);
SELECT '1 2'::int2vector::text, length('23 25'::oidvector::text), '1 2'::int2vector::int4[];
SELECT '{1,2}'::int2[]::int2vector;
SELECT '1 x'::int2vector;
SELECT '1 2'::int2vector = '1 2'::int2vector, '1 2'::int2vector = '1 3'::int2vector;
SELECT 2 = ANY ('1 2'::int2vector), 3 = ANY ('1 2'::int2vector);
SELECT x FROM unnest('5 6 7'::int2vector) x ORDER BY x;
SELECT typname, typelem, typcategory FROM pg_type WHERE oid IN (22, 30) ORDER BY oid;

CREATE TABLE t (a int, b text, c date, PRIMARY KEY (a, b));
CREATE UNIQUE INDEX t_u ON t (c, b DESC);
CREATE INDEX t_i ON t (b DESC NULLS LAST, a);
SELECT indexrelid::regclass, indkey, indkey[0], indkey[1], indoption, pg_typeof(indkey), pg_typeof(indclass)
  FROM pg_index WHERE indrelid = 't'::regclass ORDER BY 1;
SELECT pg_get_indexdef('t_u'::regclass), pg_get_indexdef('t_i'::regclass);
SELECT a.attname FROM pg_index i JOIN pg_attribute a ON a.attrelid = i.indrelid AND a.attnum = ANY (i.indkey)
  WHERE i.indexrelid = 't_u'::regclass ORDER BY 1;

CREATE FUNCTION f2(a int, b text) RETURNS int LANGUAGE sql AS 'SELECT 1';
CREATE FUNCTION f0() RETURNS int LANGUAGE sql AS 'SELECT 1';
SELECT proname, proargtypes, pg_typeof(proargtypes), proargtypes[0], proargtypes[1] FROM pg_proc WHERE proname IN ('f0', 'f2') ORDER BY 1;

-- A name as PostgreSQL's char[64].
SELECT typname, typname[0], typname[1], typname[63], typname[64], typname[-1] FROM pg_type WHERE typname IN ('_int4', 'int4') ORDER BY 1;
SELECT count(*) FROM pg_type WHERE typname[0] = '_' AND typname = '_text';

-- AT as a table's alias.
SELECT at.attname FROM pg_catalog.pg_attribute at WHERE at.attrelid = 't'::regclass AND at.attnum > 0 ORDER BY at.attnum;

-- A type of public's is qualified while public is off the search path.
CREATE TYPE mood AS ENUM ('a', 'b');
CREATE DOMAIN posint AS int CHECK (VALUE > 0);
CREATE TYPE pair AS (x int, y text);
CREATE TABLE u (m mood DEFAULT 'a', p posint, q pair);
SELECT format_type('mood'::regtype, NULL), format_type('posint'::regtype, NULL), format_type('pair'::regtype, NULL);
SET search_path = '';
SELECT pg_catalog.format_type('public.mood'::pg_catalog.regtype, NULL), pg_catalog.format_type('public.posint'::pg_catalog.regtype, NULL),
       pg_catalog.format_type('public.pair'::pg_catalog.regtype, NULL), pg_catalog.format_type('public._mood'::pg_catalog.regtype, NULL);
SELECT pg_catalog.pg_get_expr(adbin, adrelid) FROM pg_catalog.pg_attrdef WHERE adrelid = 'public.u'::pg_catalog.regclass;
SELECT 'public.mood'::pg_catalog.regtype, 'public.posint'::pg_catalog.regtype;
RESET search_path;
SELECT 'mood'::regtype, 'posint'::regtype;

-- A view's definition ends with a semicolon.
CREATE VIEW v AS SELECT a FROM t;
SELECT right(pg_get_viewdef('v'::regclass), 1), right(pg_get_viewdef('v'::regclass, true), 1), right(definition, 1) FROM pg_views WHERE viewname = 'v';

-- initdb's comments; an extension's.
SELECT obj_description('public'::regnamespace, 'pg_namespace');
CREATE EXTENSION pg_trgm;
SELECT obj_description(oid, 'pg_extension') FROM pg_extension WHERE extname = 'pg_trgm';
COMMENT ON EXTENSION pg_trgm IS 'trigrams';
SELECT obj_description(oid, 'pg_extension') FROM pg_extension WHERE extname = 'pg_trgm';
COMMENT ON EXTENSION pg_trgm IS NULL;
SELECT obj_description(oid, 'pg_extension') FROM pg_extension WHERE extname = 'pg_trgm';
COMMENT ON EXTENSION nosuch IS 'x';
DROP EXTENSION pg_trgm;

-- The catalog's relations and columns pg_dump reads.
SELECT lanname, lanispl, lanpltrusted FROM pg_language ORDER BY oid;
SELECT count(*) FROM pg_init_privs WHERE classoid = 'pg_class'::regclass AND objoid = 't'::regclass;
SELECT count(*) FROM pg_transform;
SELECT count(*) FROM pg_largeobject_metadata;
SELECT count(*) FROM pg_seclabels;
SELECT count(*) FROM pg_foreign_table;
SELECT count(*) FROM pg_shseclabel;
SELECT relfrozenxid IS NOT NULL, relminmxid IS NOT NULL FROM pg_class WHERE oid = 't'::regclass;
SELECT prosupport, prosqlbody IS NULL, probin FROM pg_proc WHERE proname = 'f2';
SELECT conperiod FROM pg_constraint WHERE conname = 't_pkey';
SELECT dathasloginevt FROM pg_database WHERE datname = current_database();
SELECT attfdwoptions FROM pg_attribute WHERE attrelid = 't'::regclass AND attname = 'a';
SELECT collname, collnamespace::regnamespace FROM pg_collation WHERE collname IN ('C', 'POSIX', 'default') ORDER BY 1;
SELECT attname, attstorage FROM pg_attribute WHERE attrelid = 'u'::regclass AND attnum > 0 ORDER BY attnum;
CREATE TYPE fr AS RANGE (subtype = float8);
CREATE TYPE tr AS RANGE (subtype = text);
SELECT rngtypid::regtype, opc.opcname, opc.opcdefault, rngcollation = st.typcollation
  FROM pg_range r JOIN pg_type st ON st.oid = r.rngsubtype JOIN pg_opclass opc ON opc.oid = r.rngsubopc
  WHERE rngtypid IN ('fr'::regtype, 'tr'::regtype) ORDER BY 1;
CREATE FUNCTION sq(x int) RETURNS int LANGUAGE sql IMMUTABLE RETURN x * x;
SELECT pg_get_function_sqlbody('sq'::regproc) IS NOT NULL, pg_get_function_sqlbody('f2'::regproc), prosqlbody IS NOT NULL FROM pg_proc WHERE proname = 'sq';

-- The settings a dump's header sets.
SET transaction_timeout = 0;
SET xmloption = content;
SET default_tablespace = '';
SET default_table_access_method = heap;
SET synchronize_seqscans = off;
SHOW transaction_timeout;
SHOW xmloption;
SHOW default_table_access_method;
SHOW synchronize_seqscans;
SET xmloption = nonsense;
SET default_table_access_method = nosuch;
