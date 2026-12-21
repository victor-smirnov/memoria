-- G3b (docs/sql-pg-gaps-design.md): domains.
CREATE DOMAIN posint AS int CHECK (VALUE > 0);
CREATE DOMAIN small posint DEFAULT 5 CONSTRAINT lt100 CHECK (VALUE < 100) NOT NULL;
CREATE DOMAIN code AS varchar(4) CHECK (VALUE ~ '^[A-Z]+$');
CREATE DOMAIN bad AS int CHECK (x > 0);
CREATE DOMAIN bad AS int NULL NOT NULL;
CREATE DOMAIN bad AS int DEFAULT 1 DEFAULT 2;
CREATE DOMAIN bad AS int DEFAULT 'x';
CREATE DOMAIN bad AS nosuchtype;
CREATE DOMAIN posint AS int;
SELECT typname, typtype, format_type(typbasetype, typtypmod), typnotnull, typdefault FROM pg_type
  WHERE typname IN ('posint', 'small', 'code') ORDER BY 1;
-- casts
SELECT 5::posint, 7::small, 'AB'::code;
SELECT (-1)::posint;
SELECT 200::small;
SELECT 0::small;
SELECT NULL::small;
SELECT NULL::posint IS NULL;
SELECT 'ABCDE'::code;
SELECT 'ab'::code;
SELECT '42'::small + 1;
SELECT CAST(x AS posint) FROM (VALUES (1), (-3)) v(x);
-- columns
CREATE TABLE t (id int PRIMARY KEY, a posint, b small, c code);
INSERT INTO t VALUES (1, 1, 2, 'X');
INSERT INTO t VALUES (2, -1, 2, 'X');
INSERT INTO t VALUES (2, 1, 200, 'X');
INSERT INTO t VALUES (2, 1, -2, 'X');
INSERT INTO t VALUES (2, 1, NULL, 'X');
INSERT INTO t VALUES (2, 1, 2, 'xy');
INSERT INTO t VALUES (2, 1, 2, 'XYZWV');
INSERT INTO t (id, a) VALUES (3, 3);
UPDATE t SET a = 0 WHERE id = 1;
UPDATE t SET b = b + 1;
SELECT * FROM t ORDER BY id;
SELECT attname, format_type(atttypid, atttypmod), atthasdef FROM pg_attribute WHERE attrelid = 't'::regclass AND attnum > 0 ORDER BY attnum;
SELECT column_name, data_type, domain_name, column_default FROM information_schema.columns WHERE table_name = 't' ORDER BY ordinal_position;
SELECT 'posint'::regtype, 'small'::regtype::oid = (SELECT oid FROM pg_type WHERE typname = 'small');
-- ALTER DOMAIN
ALTER DOMAIN posint ADD CONSTRAINT lt3 CHECK (VALUE < 3);
ALTER DOMAIN posint ADD CONSTRAINT lt10 CHECK (VALUE < 10);
ALTER DOMAIN posint ADD CONSTRAINT lt10 CHECK (VALUE < 20);
INSERT INTO t VALUES (4, 11, 2, 'X');
ALTER DOMAIN posint ADD CONSTRAINT lt2 CHECK (VALUE < 2) NOT VALID;
INSERT INTO t VALUES (4, 2, 2, 'X');
ALTER DOMAIN posint VALIDATE CONSTRAINT lt2;
ALTER DOMAIN posint DROP CONSTRAINT lt2;
ALTER DOMAIN posint DROP CONSTRAINT lt2;
ALTER DOMAIN posint DROP CONSTRAINT IF EXISTS lt2;
ALTER DOMAIN posint RENAME CONSTRAINT lt10 TO below10;
INSERT INTO t VALUES (4, 12, 2, 'X');
ALTER DOMAIN small DROP NOT NULL;
INSERT INTO t VALUES (5, 1, NULL, 'X');
ALTER DOMAIN small SET NOT NULL;
DELETE FROM t WHERE id = 5;
ALTER DOMAIN small SET NOT NULL;
ALTER DOMAIN small SET DEFAULT 7;
INSERT INTO t (id, a) VALUES (6, 4);
ALTER DOMAIN small DROP DEFAULT;
INSERT INTO t (id, a) VALUES (7, 4);
SELECT * FROM t ORDER BY id;
ALTER DOMAIN nosuch SET NOT NULL;
CREATE TYPE mood AS ENUM ('sad', 'ok');
ALTER DOMAIN mood SET NOT NULL;
DROP DOMAIN mood;
-- domains over enums, arrays
CREATE DOMAIN happyish AS mood CHECK (VALUE <> 'sad');
SELECT 'ok'::happyish;
SELECT 'sad'::happyish;
CREATE DOMAIN ints AS int[] CHECK (cardinality(VALUE) < 3);
SELECT '{1,2}'::ints;
SELECT '{1,2,3}'::ints;
-- ALTER TABLE with domains
ALTER TABLE t ADD d posint;
ALTER TABLE t ALTER c TYPE text;
ALTER TABLE t ALTER c TYPE code;
ALTER TABLE t ALTER a TYPE int;
INSERT INTO t VALUES (8, -5, 2, 'x');
-- DROP
DROP DOMAIN posint;
DROP DOMAIN happyish;
DROP TYPE mood;
DROP DOMAIN IF EXISTS nosuch;
DROP DOMAIN nosuch;
DROP TABLE t;
DROP DOMAIN small, posint, code, ints;
