-- F58 C4: COPY FREEZE's rule, the defaults COPY prepares, datetime input with
-- punctuation (copy2.sql's and copy.sql's cases).
CREATE TABLE fz (a text);
COPY fz FROM stdin CSV FREEZE;
x
\.
BEGIN;
CREATE TABLE fz2 (a text);
COPY fz2 FROM stdin CSV FREEZE;
a
\.
SAVEPOINT s1;
COPY fz2 FROM stdin CSV FREEZE;
b
\.
ROLLBACK TO s1;
TRUNCATE fz;
COPY fz FROM stdin CSV FREEZE;
c
\.
RELEASE s1;
COPY fz FROM stdin CSV FREEZE;
d
\.
SAVEPOINT a;
SAVEPOINT b;
TRUNCATE fz2;
ROLLBACK TO b;
RELEASE a;
COPY fz2 FROM stdin CSV FREEZE;
e
\.
COMMIT;
BEGIN;
TRUNCATE fz;
SAVEPOINT s2;
COPY fz FROM stdin CSV FREEZE;
f
\.
COMMIT;
SELECT * FROM fz ORDER BY a;
SELECT * FROM fz2 ORDER BY a;
TRUNCATE fz;
COPY fz FROM stdin CSV FREEZE;
\.
DROP TABLE fz, fz2;

-- A default too long for its column: only when COPY uses it.
CREATE TABLE od (col1 varchar(5) DEFAULT 'more than 5 chars', col2 varchar(5));
COPY od FROM stdin;
abc	def
\.
COPY od (col2) FROM stdin;
\.
COPY od FROM stdin (DEFAULT '');
\.
INSERT INTO od (col2) VALUES ('x');
SELECT * FROM od;
CREATE TABLE od2 (c numeric(3,1) DEFAULT 12345);
CREATE TABLE od3 (c int DEFAULT 'abc');
DROP TABLE od, od2;

-- Punctuation in a date's or time's text only separates.
CREATE TABLE cd (id int, ts timestamp, d date);
COPY cd FROM stdin;
1	'2022-07-04'	'2022-07-05'
2	(2022-07-06 10:30)	"2022-07-07"
\.
SELECT * FROM cd ORDER BY id;
SELECT '''2022-07-04'''::timestamp, '(2022-07-04)'::date, '''infinity'''::date, '"10:30"'::time;
DROP TABLE cd;
