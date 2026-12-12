-- COPY FROM STDIN's data from the script, \copy with the client's files
-- (docs/sql-copy-design.md, C2).
CREATE TABLE cp (a int, b text);
COPY cp FROM stdin;
1	one
2	two
\.
COPY cp TO STDOUT;
COPY cp TO STDOUT (FORMAT csv, HEADER);
\copy cp to 'cp.csv' (format csv)
\copy cp from 'cp.csv' (format csv)
SELECT a, b FROM cp ORDER BY a, b;
\copy (SELECT a FROM cp WHERE a = 1) to 'one.txt'
\copy cp (a) from 'one.txt'
SELECT count(*), count(b) FROM cp;
COPY cp FROM stdin;
x	bad
3	three
\.
SELECT count(*) FROM cp;
\copy cp from 'missing.csv'
SELECT 'end';
