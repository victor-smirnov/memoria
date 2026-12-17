-- Series 13 H-R15 (docs/pg-gaps-cluster-review.md): CL7's predefined roles as an
-- attacker's ladder: pg_database_owner's ownership chains, pg_signal_backend
-- against superusers, pg_read_all_data / pg_write_all_data on catalogs and under
-- row security, membership options (INHERIT, SET, ADMIN), cycles through the
-- predefined roles' own memberships, reserved names, and privilege functions.
CREATE ROLE p_owner;
CREATE ROLE p_alice;
CREATE ROLE p_bob;
CREATE ROLE p_eve;
CREATE ROLE p_noinh NOINHERIT;
CREATE ROLE p_cr CREATEROLE;
GRANT p_owner TO p_bob;
DO $$ BEGIN EXECUTE format('ALTER DATABASE %I OWNER TO p_owner', current_database()); END $$;
SELECT pg_has_role('p_owner', 'pg_database_owner', 'MEMBER'), pg_has_role('p_bob', 'pg_database_owner', 'MEMBER'),
       pg_has_role('p_bob', 'pg_database_owner', 'USAGE'), pg_has_role('p_eve', 'pg_database_owner', 'MEMBER');
SELECT pg_has_role('p_owner', 'pg_database_owner', 'MEMBER WITH ADMIN OPTION');

-- pg_database_owner: no explicit members, no memberships, no login
GRANT pg_database_owner TO p_alice;
GRANT p_alice TO pg_database_owner;
ALTER ROLE pg_database_owner LOGIN;
ALTER ROLE pg_database_owner RENAME TO p_dbo;
DROP ROLE pg_database_owner;
CREATE ROLE pg_mine;
ALTER ROLE p_eve RENAME TO pg_eve;
ALTER ROLE pg_monitor SET work_mem = '1MB';
ALTER ROLE pg_read_all_data WITH SUPERUSER;
COMMENT ON ROLE pg_monitor IS 'x';
SELECT rolname, rolsuper, rolinherit, rolcanlogin FROM pg_roles WHERE rolname LIKE 'pg\_%' ORDER BY rolname;

-- objects owned by pg_database_owner: the database's owner and its members own them
CREATE SCHEMA p_s;
CREATE TABLE p_s.t (a int, s text);
INSERT INTO p_s.t VALUES (1, 'one'), (2, 'two');
ALTER SCHEMA p_s OWNER TO pg_database_owner;
ALTER TABLE p_s.t OWNER TO pg_database_owner;
SELECT nspname, pg_get_userbyid(nspowner) FROM pg_namespace WHERE nspname = 'p_s';
SET ROLE p_bob;
SELECT * FROM p_s.t ORDER BY a;
ALTER TABLE p_s.t ADD COLUMN c int;
GRANT SELECT ON p_s.t TO p_eve;
CREATE TABLE p_s.bobs (x int);
SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 'bobs';
RESET ROLE;
SET ROLE p_eve;
SELECT * FROM p_s.t ORDER BY a;
ALTER TABLE p_s.t ADD COLUMN d int;
DROP TABLE p_s.t;
RESET ROLE;
SET ROLE p_owner;
SET ROLE pg_database_owner;
SELECT current_user;
DROP TABLE p_s.bobs;
RESET ROLE;
-- a NOINHERIT member of the owner: ownership by SET ROLE only
GRANT p_owner TO p_noinh;
SET ROLE p_noinh;
SELECT * FROM p_s.t ORDER BY a;
SET ROLE p_owner;
SELECT count(*) FROM p_s.t;
RESET ROLE;
-- the owner changes: the chain follows it
DO $$ BEGIN EXECUTE format('ALTER DATABASE %I OWNER TO p_alice', current_database()); END $$;
SET ROLE p_bob;
SELECT * FROM p_s.t ORDER BY a;
RESET ROLE;
SET ROLE p_alice;
SELECT * FROM p_s.t ORDER BY a;
ALTER TABLE p_s.t OWNER TO p_alice;
ALTER TABLE p_s.t OWNER TO pg_database_owner;
RESET ROLE;
DO $$ BEGIN EXECUTE format('ALTER DATABASE %I OWNER TO pg_database_owner', current_database()); END $$;
DO $$ BEGIN EXECUTE format('ALTER DATABASE %I OWNER TO pg_monitor', current_database()); END $$;
SELECT pg_get_userbyid(datdba) FROM pg_database WHERE datname = current_database();
DO $$ BEGIN EXECUTE format('ALTER DATABASE %I OWNER TO p_owner', current_database()); END $$;

-- pg_read_all_data / pg_write_all_data: catalogs, row security, sequences, schemas
GRANT pg_read_all_data TO p_alice;
GRANT pg_write_all_data TO p_eve;
CREATE SCHEMA p_hidden;
REVOKE ALL ON SCHEMA p_hidden FROM PUBLIC;
CREATE TABLE p_hidden.secret (id int, v text);
INSERT INTO p_hidden.secret VALUES (1, 'x'), (2, 'y');
CREATE SEQUENCE p_hidden.sq;
CREATE TABLE p_hidden.rls (id int, who name);
INSERT INTO p_hidden.rls VALUES (1, 'p_alice'), (2, 'p_bob');
ALTER TABLE p_hidden.rls ENABLE ROW LEVEL SECURITY;
CREATE POLICY mine ON p_hidden.rls USING (who = current_user);
SET ROLE p_alice;
SELECT * FROM p_hidden.secret ORDER BY id;
SELECT * FROM p_hidden.rls ORDER BY id;
SELECT nextval('p_hidden.sq');
SELECT last_value FROM p_hidden.sq;
INSERT INTO p_hidden.secret VALUES (3, 'z');
SELECT rolname, rolpassword IS NULL FROM pg_authid WHERE rolname = 'p_bob';
UPDATE pg_authid SET rolsuper = true WHERE rolname = 'p_alice';
RESET ROLE;
SET ROLE p_eve;
INSERT INTO p_hidden.secret VALUES (3, 'z');
UPDATE p_hidden.secret SET v = 'w' WHERE id = 1;
UPDATE p_hidden.secret SET v = v || '!' WHERE id = 1;
DELETE FROM p_hidden.secret WHERE id = 3;
DELETE FROM p_hidden.secret WHERE true;
SELECT * FROM p_hidden.secret;
SELECT nextval('p_hidden.sq');
SELECT setval('p_hidden.sq', 100);
INSERT INTO p_hidden.rls VALUES (3, 'p_bob');
UPDATE p_hidden.rls SET who = 'p_eve';
UPDATE pg_authid SET rolsuper = true WHERE rolname = 'p_eve';
DELETE FROM pg_authid WHERE rolname = 'p_bob';
INSERT INTO pg_namespace (nspname, nspowner) VALUES ('evil', 10);
TRUNCATE p_hidden.secret;
CREATE TABLE p_hidden.mine (x int);
RESET ROLE;
SELECT * FROM p_hidden.secret ORDER BY id;
SELECT * FROM p_hidden.rls ORDER BY id;
SELECT has_table_privilege('p_alice', 'p_hidden.secret', 'SELECT'), has_table_privilege('p_alice', 'p_hidden.secret', 'INSERT'),
       has_table_privilege('p_eve', 'p_hidden.secret', 'SELECT'), has_table_privilege('p_eve', 'p_hidden.secret', 'UPDATE'),
       has_table_privilege('p_eve', 'p_hidden.secret', 'TRUNCATE'), has_table_privilege('p_alice', 'pg_authid', 'SELECT'),
       has_table_privilege('p_eve', 'pg_authid', 'UPDATE');
SELECT has_schema_privilege('p_alice', 'p_hidden', 'USAGE'), has_schema_privilege('p_alice', 'p_hidden', 'CREATE'),
       has_schema_privilege('p_eve', 'p_hidden', 'USAGE'), has_sequence_privilege('p_alice', 'p_hidden.sq', 'SELECT'),
       has_sequence_privilege('p_alice', 'p_hidden.sq', 'USAGE'), has_sequence_privilege('p_eve', 'p_hidden.sq', 'UPDATE');
SELECT has_column_privilege('p_alice', 'p_hidden.secret', 'v', 'SELECT'), has_column_privilege('p_eve', 'p_hidden.secret', 'v', 'UPDATE');

-- membership options: INHERIT FALSE, SET FALSE
REVOKE pg_read_all_data FROM p_alice;
GRANT pg_read_all_data TO p_alice WITH INHERIT FALSE;
SET ROLE p_alice;
SELECT * FROM p_hidden.secret ORDER BY id;
SET ROLE pg_read_all_data;
SELECT * FROM p_hidden.secret ORDER BY id;
RESET ROLE;
REVOKE pg_read_all_data FROM p_alice;
GRANT pg_read_all_data TO p_alice WITH SET FALSE;
SET ROLE p_alice;
SELECT * FROM p_hidden.secret ORDER BY id;
SET ROLE pg_read_all_data;
RESET ROLE;
GRANT pg_read_all_data TO p_noinh;
SET ROLE p_noinh;
SELECT * FROM p_hidden.secret ORDER BY id;
RESET ROLE;
SELECT has_table_privilege('p_noinh', 'p_hidden.secret', 'SELECT'), pg_has_role('p_noinh', 'pg_read_all_data', 'USAGE'),
       pg_has_role('p_noinh', 'pg_read_all_data', 'MEMBER'), pg_has_role('p_noinh', 'pg_read_all_data', 'SET');

-- ADMIN: who may hand a predefined role on
GRANT pg_signal_backend TO p_alice WITH ADMIN OPTION;
SET ROLE p_alice;
GRANT pg_signal_backend TO p_bob;
GRANT pg_read_all_stats TO p_bob;
REVOKE pg_signal_backend FROM p_bob;
RESET ROLE;
SET ROLE p_cr;
GRANT pg_monitor TO p_bob;
GRANT pg_checkpoint TO p_cr;
CREATE ROLE p_made;
GRANT pg_monitor TO p_made;
DROP ROLE p_made;
RESET ROLE;
SET ROLE p_bob;
GRANT pg_signal_backend TO p_eve;
RESET ROLE;
SELECT r.rolname, m.rolname AS member, a.admin_option FROM pg_auth_members a JOIN pg_roles r ON r.oid = a.roleid
  JOIN pg_roles m ON m.oid = a.member WHERE m.rolname LIKE 'p\_%' ORDER BY 1, 2;

-- cycles through the predefined roles' own memberships
GRANT pg_monitor TO pg_read_all_stats;
GRANT pg_monitor TO pg_stat_scan_tables;
GRANT p_alice TO pg_monitor;
GRANT pg_monitor TO p_alice;
GRANT p_alice TO pg_read_all_settings;
REVOKE pg_read_all_settings FROM pg_monitor;
SELECT pg_has_role('pg_monitor', 'pg_read_all_settings', 'MEMBER');
GRANT pg_read_all_settings TO pg_monitor;
SELECT pg_has_role('pg_monitor', 'pg_read_all_settings', 'MEMBER');
GRANT pg_signal_backend TO pg_signal_backend;
GRANT pg_database_owner TO pg_monitor;

-- pg_signal_backend against superusers and other roles
SET ROLE p_eve;
SELECT pg_cancel_backend(pg_backend_pid());
SELECT pg_terminate_backend(pg_backend_pid(), 1);
SELECT pg_cancel_backend(0);
SELECT pg_cancel_backend(NULL);
SELECT pg_terminate_backend(-1);
RESET ROLE;
SET ROLE p_bob;
SELECT pg_cancel_backend(pid) FROM pg_stat_activity WHERE pid = pg_backend_pid();
RESET ROLE;
-- SET SESSION AUTHORIZATION: the session stays its login role's (a superuser's)
SET SESSION AUTHORIZATION p_eve;
SELECT usename FROM pg_stat_activity WHERE pid = pg_backend_pid();
SELECT pg_cancel_backend(pg_backend_pid());
SELECT pg_terminate_backend(pg_backend_pid());
RESET SESSION AUTHORIZATION;
-- pg_stat_activity: another role's row hidden without pg_read_all_stats
SET ROLE p_eve;
SELECT usename, query IS NULL OR query = '<insufficient privilege>' AS hidden FROM pg_stat_activity WHERE pid = pg_backend_pid();
RESET ROLE;

-- pg_checkpoint, pg_maintain
SET ROLE p_eve;
CHECKPOINT;
RESET ROLE;
GRANT pg_checkpoint TO p_eve;
SET ROLE p_eve;
CHECKPOINT;
RESET ROLE;
CREATE MATERIALIZED VIEW p_hidden.mv AS SELECT count(*) AS n FROM p_hidden.secret;
SET ROLE p_bob;
REFRESH MATERIALIZED VIEW p_hidden.mv;
RESET ROLE;
GRANT pg_maintain TO p_bob;
SET ROLE p_bob;
REFRESH MATERIALIZED VIEW p_hidden.mv;
SELECT * FROM p_hidden.mv;
ANALYZE p_hidden.secret;
RESET ROLE;
SELECT has_table_privilege('p_bob', 'p_hidden.mv', 'MAINTAIN'), has_table_privilege('p_eve', 'p_hidden.mv', 'MAINTAIN');

-- the predefined roles' OIDs, names and pg_has_role on unknown names
SELECT oid, rolname FROM pg_roles WHERE rolname IN ('pg_database_owner', 'pg_read_all_data', 'pg_write_all_data', 'pg_monitor',
  'pg_signal_backend', 'pg_checkpoint', 'pg_maintain') ORDER BY oid;
SELECT oid FROM pg_roles WHERE rolname = 'pg_signal_autovacuum_worker';
-- role comments are the cluster's (pg_shdescription)
COMMENT ON ROLE p_alice IS 'alice';
COMMENT ON ROLE pg_monitor IS 'monitor';
SELECT rolname, shobj_description(oid, 'pg_authid') FROM pg_roles WHERE rolname IN ('p_alice', 'pg_monitor', 'p_bob') ORDER BY 1;
COMMENT ON ROLE pg_monitor IS NULL;
SELECT shobj_description(oid, 'pg_authid') FROM pg_roles WHERE rolname = 'pg_monitor';
SELECT pg_has_role('p_alice', 'pg_nonesuch', 'MEMBER');
SELECT pg_has_role('pg_nonesuch', 'pg_monitor', 'MEMBER');
SELECT pg_has_role('p_alice', 'pg_monitor', 'FLY');
SELECT 'pg_monitor'::regrole::oid = 3373;

-- REASSIGN / DROP OWNED of and to the predefined roles
REASSIGN OWNED BY pg_database_owner TO p_alice;
REASSIGN OWNED BY p_alice TO pg_database_owner;
DROP OWNED BY pg_read_all_data;
DROP OWNED BY pg_database_owner;
SELECT pg_get_userbyid(relowner) FROM pg_class WHERE relname = 't' AND relnamespace = 'p_s'::regnamespace;

-- clean up (roles are the cluster's)
DROP SCHEMA p_s CASCADE;
DROP SCHEMA p_hidden CASCADE;
DO $$ BEGIN EXECUTE format('ALTER DATABASE %I OWNER TO postgres', current_database()); END $$;
DROP ROLE p_owner;
DROP ROLE p_alice;
DROP ROLE p_bob;
DROP ROLE p_eve;
DROP ROLE p_noinh;
DROP ROLE p_cr;
