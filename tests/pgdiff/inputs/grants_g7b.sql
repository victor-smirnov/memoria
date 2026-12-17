-- G7b (docs/sql-pg-gaps-design.md, R4): GRANT, REVOKE, ACLs, has_*_privilege.
CREATE ROLE g_alice;
CREATE ROLE g_bob;
CREATE ROLE g_carol;
CREATE TABLE g_t (a int, b text, c int);
CREATE VIEW g_v AS SELECT a FROM g_t;
CREATE SEQUENCE g_s;
CREATE SCHEMA g_sch;
CREATE FUNCTION g_f(int) RETURNS int LANGUAGE sql AS 'SELECT $1';
CREATE TYPE g_e AS ENUM ('x');
CREATE DOMAIN g_d AS int;
SELECT relname, relacl FROM pg_class WHERE relname IN ('g_t', 'g_v', 'g_s') ORDER BY 1;
GRANT SELECT ON g_t TO g_alice;
GRANT INSERT, UPDATE ON TABLE g_t TO g_bob WITH GRANT OPTION;
GRANT SELECT (a, b), UPDATE (c) ON g_t TO g_carol;
GRANT ALL ON g_v TO PUBLIC;
GRANT USAGE ON SEQUENCE g_s TO g_alice;
GRANT ALL PRIVILEGES ON SCHEMA g_sch TO g_bob;
GRANT EXECUTE ON FUNCTION g_f(int) TO g_alice;
REVOKE EXECUTE ON FUNCTION g_f(int) FROM PUBLIC;
GRANT USAGE ON TYPE g_e TO g_bob;
GRANT USAGE ON DOMAIN g_d TO g_carol;
SELECT relname, relacl FROM pg_class WHERE relname IN ('g_t', 'g_v', 'g_s') ORDER BY 1;
SELECT attname, attacl FROM pg_attribute WHERE attrelid = 'g_t'::regclass AND attnum > 0 ORDER BY attnum;
SELECT nspname, nspacl FROM pg_namespace WHERE nspname IN ('g_sch', 'public') ORDER BY 1;
SELECT proname, proacl FROM pg_proc WHERE proname = 'g_f';
SELECT typname, typacl FROM pg_type WHERE typname IN ('g_e', 'g_d') ORDER BY 1;
-- errors
GRANT FOO ON g_t TO g_alice;
GRANT USAGE ON g_t TO g_alice;
GRANT EXECUTE ON SCHEMA g_sch TO g_alice;
GRANT SELECT ON nosuch TO g_alice;
GRANT SELECT ON g_t TO nosuch;
GRANT SELECT (nosuch) ON g_t TO g_alice;
GRANT DELETE (a) ON g_t TO g_alice;
GRANT SELECT ON SEQUENCE g_t TO g_alice;
GRANT SELECT ON SCHEMA nosuch TO g_alice;
GRANT ALL ON TABLE g_s TO g_alice;
SELECT relacl FROM pg_class WHERE relname = 'g_s';
GRANT SELECT ON g_t TO PUBLIC WITH GRANT OPTION;
-- has_*_privilege
SELECT has_table_privilege('g_alice', 'g_t', 'SELECT'), has_table_privilege('g_alice', 'g_t', 'INSERT'),
       has_table_privilege('g_bob', 'g_t', 'insert with grant option'), has_table_privilege('g_alice', 'g_t', 'select with grant option');
SELECT has_table_privilege('g_alice', 'g_t', 'SELECT, INSERT'), has_table_privilege('g_carol', 'g_t', 'SELECT');
SELECT has_column_privilege('g_carol', 'g_t', 'a', 'SELECT'), has_column_privilege('g_carol', 'g_t', 'c', 'SELECT'),
       has_column_privilege('g_carol', 'g_t', 'c', 'UPDATE'), has_column_privilege('g_alice', 'g_t', 'c', 'SELECT');
SELECT has_any_column_privilege('g_carol', 'g_t', 'SELECT'), has_any_column_privilege('g_bob', 'g_t', 'SELECT');
SELECT has_column_privilege('g_carol', 'g_t', 'nosuch', 'SELECT');
SELECT has_column_privilege('g_carol', 'g_t', 99::int2, 'SELECT');
SELECT has_table_privilege('g_alice', 'g_v', 'DELETE'), has_table_privilege('public', 'g_v', 'DELETE');
SELECT has_sequence_privilege('g_alice', 'g_s', 'USAGE'), has_sequence_privilege('g_bob', 'g_s', 'USAGE');
SELECT has_sequence_privilege('g_alice', 'g_t', 'USAGE');
SELECT has_schema_privilege('g_bob', 'g_sch', 'CREATE'), has_schema_privilege('g_alice', 'g_sch', 'USAGE'),
       has_schema_privilege('g_alice', 'public', 'USAGE'), has_schema_privilege('g_alice', 'public', 'CREATE');
SELECT has_function_privilege('g_alice', 'g_f(int)', 'EXECUTE'), has_function_privilege('g_bob', 'g_f(integer)', 'EXECUTE');
SELECT has_type_privilege('g_bob', 'g_e', 'USAGE'), has_type_privilege('g_alice', 'g_e', 'USAGE');
SELECT has_table_privilege('g_t', 'SELECT'), has_table_privilege('nosuch', 'SELECT');
SELECT has_table_privilege('g_alice', 'g_t', 'BOGUS');
SELECT has_schema_privilege('g_alice', 'nosuch', 'USAGE');
SELECT has_database_privilege('g_alice', current_database(), 'CONNECT'), has_database_privilege('g_alice', current_database(), 'CREATE');
-- REVOKE
REVOKE UPDATE ON g_t FROM g_bob;
SELECT relacl FROM pg_class WHERE relname = 'g_t';
SET ROLE g_bob;
GRANT INSERT ON g_t TO g_carol;
GRANT INSERT, DELETE ON g_t TO g_alice;
GRANT DELETE ON g_t TO g_alice;
RESET ROLE;
SELECT relacl FROM pg_class WHERE relname = 'g_t';
SET ROLE g_alice;
GRANT SELECT ON g_t TO g_carol;
GRANT TRUNCATE ON g_t TO g_carol;
RESET ROLE;
REVOKE INSERT ON g_t FROM g_bob;
REVOKE GRANT OPTION FOR INSERT ON g_t FROM g_bob;
SELECT relacl FROM pg_class WHERE relname = 'g_t';
REVOKE GRANT OPTION FOR INSERT ON g_t FROM g_bob CASCADE;
SELECT relacl FROM pg_class WHERE relname = 'g_t';
REVOKE SELECT ON g_t FROM g_carol;
SELECT attname, attacl FROM pg_attribute WHERE attrelid = 'g_t'::regclass AND attnum > 0 ORDER BY attnum;
REVOKE ALL ON g_v FROM PUBLIC;
SELECT relacl FROM pg_class WHERE relname = 'g_v';
-- information_schema
SELECT grantor, grantee, table_name, privilege_type, is_grantable, with_hierarchy FROM information_schema.table_privileges
WHERE table_name LIKE 'g\_%' ORDER BY 2, 3, 4;
SELECT grantee, table_name, column_name, privilege_type FROM information_schema.column_privileges
WHERE table_name = 'g_t' AND grantee LIKE 'g\_%' ORDER BY 1, 2, 3, 4;
SELECT grantee, routine_name, privilege_type FROM information_schema.routine_privileges WHERE routine_name = 'g_f' ORDER BY 1;
SELECT grantee, object_name, object_type FROM information_schema.usage_privileges WHERE object_name LIKE 'g\_%' ORDER BY 1, 2;
-- owners and ACLs
ALTER TABLE g_t OWNER TO g_alice;
SELECT relacl FROM pg_class WHERE relname = 'g_t';
DROP ROLE g_carol;
-- default privileges
ALTER DEFAULT PRIVILEGES GRANT SELECT ON TABLES TO g_bob;
ALTER DEFAULT PRIVILEGES IN SCHEMA g_sch GRANT INSERT ON TABLES TO g_carol;
ALTER DEFAULT PRIVILEGES REVOKE EXECUTE ON FUNCTIONS FROM PUBLIC;
ALTER DEFAULT PRIVILEGES IN SCHEMA g_sch GRANT USAGE ON SCHEMAS TO g_bob;
ALTER DEFAULT PRIVILEGES FOR ROLE g_alice GRANT SELECT ON SEQUENCES TO g_bob;
SELECT pg_get_userbyid(defaclrole), defaclnamespace = 0 AS global, defaclobjtype, defaclacl FROM pg_default_acl ORDER BY 1, 2, 3;
CREATE TABLE g_sch.g_new (x int);
CREATE TABLE g_new2 (x int);
CREATE FUNCTION g_f2() RETURNS int LANGUAGE sql AS 'SELECT 1';
SELECT relname, relacl FROM pg_class WHERE relname IN ('g_new', 'g_new2') ORDER BY 1;
SELECT proacl FROM pg_proc WHERE proname = 'g_f2';
ALTER DEFAULT PRIVILEGES REVOKE SELECT ON TABLES FROM g_bob;
ALTER DEFAULT PRIVILEGES GRANT EXECUTE ON FUNCTIONS TO PUBLIC;
ALTER DEFAULT PRIVILEGES IN SCHEMA g_sch REVOKE INSERT ON TABLES FROM g_carol;
SELECT pg_get_userbyid(defaclrole), defaclobjtype, defaclacl FROM pg_default_acl ORDER BY 1, 2;
-- ALL ... IN SCHEMA
CREATE TABLE g_sch.g_a (x int);
CREATE SEQUENCE g_sch.g_q;
GRANT SELECT ON ALL TABLES IN SCHEMA g_sch TO g_alice;
GRANT USAGE ON ALL SEQUENCES IN SCHEMA g_sch TO g_alice;
SELECT relname, relacl FROM pg_class WHERE relnamespace = 'g_sch'::regnamespace ORDER BY 1;
-- functions on aclitem
SELECT acldefault('r', 10) IS NOT NULL, array_length(acldefault('f', 10), 1);
SELECT 'g_alice=r/g_bob'::aclitem, 'g_alice=r*w/g_bob'::aclitem;
SELECT 'g_alice=q/g_bob'::aclitem;
SELECT aclcontains((SELECT relacl FROM pg_class WHERE relname = 'g_t'), 'g_alice=r/g_alice'::aclitem);
-- DROP ROLE with privileges
DROP ROLE g_bob;
DROP OWNED BY g_bob;
SELECT relname, relacl FROM pg_class WHERE relname IN ('g_t', 'g_v', 'g_s') ORDER BY 1;
DROP ROLE g_bob;
DROP SCHEMA g_sch CASCADE;
DROP TABLE g_t CASCADE;
DROP TABLE g_new2;
DROP SEQUENCE g_s;
DROP FUNCTION g_f(int);
DROP FUNCTION g_f2();
DROP TYPE g_e;
DROP DOMAIN g_d;
DROP OWNED BY g_carol;
DROP ROLE g_alice, g_carol;
