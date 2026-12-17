-- DROP SCHEMA ... CASCADE of a schema whose trigger function other schemas'
-- tables use: the triggers go with the function, listed after it (a test
-- harness's install drops and makes again its schema of a trigger function).
CREATE TABLE tq (a int);
CREATE TABLE tq2 (a int);
CREATE VIEW vq AS SELECT a FROM tq;
CREATE SCHEMA r;
CREATE TABLE r.inner_t (a int);
CREATE FUNCTION r.mark() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NULL; END $$;
CREATE FUNCTION r.other() RETURNS int LANGUAGE sql AS 'SELECT 1';
CREATE TRIGGER m AFTER INSERT ON tq FOR EACH STATEMENT EXECUTE FUNCTION r.mark();
CREATE TRIGGER m AFTER INSERT ON tq2 FOR EACH STATEMENT EXECUTE FUNCTION r.mark();
CREATE TRIGGER m AFTER INSERT ON r.inner_t FOR EACH STATEMENT EXECUTE FUNCTION r.mark();
CREATE FUNCTION r.vins() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NULL; END $$;
CREATE TRIGGER vi INSTEAD OF INSERT ON vq FOR EACH ROW EXECUTE FUNCTION r.vins();
DROP SCHEMA r;
DROP SCHEMA r CASCADE;
SELECT tgname, tgrelid::regclass FROM pg_trigger WHERE NOT tgisinternal ORDER BY 1, 2;
INSERT INTO tq VALUES (1);
SELECT count(*) FROM tq;
-- Made again, as the harness's next run does.
CREATE SCHEMA r;
CREATE FUNCTION r.mark() RETURNS trigger LANGUAGE plpgsql AS $$ BEGIN RETURN NULL; END $$;
CREATE TRIGGER m AFTER INSERT ON tq FOR EACH STATEMENT EXECUTE FUNCTION r.mark();
SELECT tgname, tgrelid::regclass, tgfoid::regprocedure FROM pg_trigger WHERE NOT tgisinternal ORDER BY 1, 2;
DROP SCHEMA r CASCADE;
DROP VIEW vq;
DROP TABLE tq, tq2;
