-- F79: CREATE TABLE ... (LIKE source [INCLUDING | EXCLUDING ...]); TABLE name.
CREATE TABLE src (a int PRIMARY KEY, b text DEFAULT 'x' NOT NULL, c numeric(5,2) CHECK (c > 0),
                  d varchar(3), UNIQUE (b, c));
CREATE TABLE l1 (LIKE src);
\d l1
CREATE TABLE l2 (z int, LIKE src INCLUDING ALL, w text, CHECK (z < 3));
SELECT column_name, data_type, is_nullable, column_default FROM information_schema.columns WHERE table_name = 'l2' ORDER BY ordinal_position;
SELECT conname, contype FROM pg_constraint WHERE conrelid = 'l2'::regclass AND contype <> 'n' ORDER BY conname;
CREATE TABLE l3 (LIKE src INCLUDING DEFAULTS INCLUDING CONSTRAINTS);
SELECT column_name, data_type, is_nullable, column_default FROM information_schema.columns WHERE table_name = 'l3' ORDER BY ordinal_position;
SELECT conname, contype FROM pg_constraint WHERE conrelid = 'l3'::regclass AND contype <> 'n' ORDER BY conname;
CREATE TABLE l4 (LIKE src INCLUDING ALL EXCLUDING INDEXES EXCLUDING CONSTRAINTS);
\d l4
CREATE TABLE l5 (LIKE src INCLUDING COMMENTS INCLUDING STORAGE INCLUDING STATISTICS);
CREATE TEMP TABLE l6 (LIKE src INCLUDING ALL);
INSERT INTO l2 (a, c) VALUES (1, 1.5);
INSERT INTO l2 (a, c) VALUES (1, 2.5);
INSERT INTO l2 (a, c) VALUES (2, -1);
INSERT INTO l2 (z, a) VALUES (5, 3);
TABLE l2;
TABLE ONLY public.l2 ORDER BY a LIMIT 1;
SELECT a FROM l2 UNION ALL TABLE l1;
WITH c AS (TABLE l2) TABLE c;
CREATE TABLE bad1 (LIKE nope);
CREATE TABLE bad2 (a int, LIKE src);
CREATE TABLE bad3 (id int PRIMARY KEY, LIKE src INCLUDING INDEXES);
DROP TABLE src, l1, l2, l3, l4, l5, l6;
