-- COPY FROM STDIN in the text and CSV formats (F58 C2, docs/sql-copy-design.md).
CREATE TABLE cf (a int, b text, c numeric DEFAULT 7.5, d varchar(4));
COPY cf FROM stdin;
1	one	1.5	ab
2	\N	2.5	\N
3	tab\there	3	x
4	esc\\back\nnl	4	\x41\102
\.
SELECT * FROM cf ORDER BY a;
COPY cf (a, b) FROM stdin;
10	ten
11	eleven
\.
SELECT * FROM cf WHERE a >= 10 ORDER BY a;
COPY cf (a, d) FROM stdin;
12	toolong
\.
COPY cf (a, b) FROM stdin;
13
\.
COPY cf (a, b) FROM stdin;
14	x	extra
\.
COPY cf (a, b) FROM stdin;
abc	x
\.
COPY cf (a, b) FROM stdin (DELIMITER ',', NULL 'NUL');
20,twenty
21,NUL
\.
SELECT * FROM cf WHERE a >= 20 ORDER BY a;
COPY cf FROM stdin (FORMAT csv);
30,"quoted, comma",30.5,q
31,"multi
line",31,"x""y"
32,,32,
33,"",33,""
\.
SELECT a, b, b IS NULL AS bn, c, d, d IS NULL AS dn FROM cf WHERE a >= 30 ORDER BY a;
COPY cf FROM stdin (FORMAT csv, HEADER);
a,b,c,d
40,forty,40,f
\.
COPY cf FROM stdin (FORMAT csv, HEADER MATCH);
a,b,c,d
41,fortyone,41,f
\.
COPY cf FROM stdin (FORMAT csv, HEADER MATCH);
a,b,x,d
42,x,42,f
\.
COPY cf FROM stdin (FORMAT csv, HEADER MATCH);
a,b,c
\.
COPY cf (a, b) FROM stdin (FORMAT csv, FORCE_NOT_NULL (b));
50,
\.
COPY cf (a, b) FROM stdin (FORMAT csv, FORCE_NULL (b));
51,""
\.
SELECT a, b, b IS NULL AS bn FROM cf WHERE a >= 50 ORDER BY a;
COPY cf (a, b) FROM stdin (FORMAT csv, FORCE_NULL (c));
\.
COPY cf (a, b) FROM stdin (FORMAT csv, FORCE_NOT_NULL (zz));
\.
COPY cf (a, b, c) FROM stdin (DEFAULT '\D');
60	sixty	\D
\.
COPY cf (a, b, d) FROM stdin (DEFAULT '\D');
61	x	\D
\.
SELECT * FROM cf WHERE a >= 60 ORDER BY a;
COPY cf (a, b) FROM stdin WHERE a > 71;
70	no
71	no
72	yes
\.
SELECT * FROM cf WHERE a >= 70 ORDER BY a;
COPY cf (a, b) FROM stdin (ON_ERROR ignore);
80	ok
x81	bad
82	ok
y83	bad
\.
COPY cf (a, b) FROM stdin (ON_ERROR ignore, LOG_VERBOSITY verbose);
84	ok
x85	bad
\.
COPY cf (a, b) FROM stdin (ON_ERROR ignore, REJECT_LIMIT 1);
86	ok
x87	bad
x88	bad
\.
SELECT * FROM cf WHERE a >= 80 ORDER BY a;
COPY cf (a, b) FROM stdin (FORMAT csv);
90,"unterminated
\.
CREATE TABLE cu (k int PRIMARY KEY, v int NOT NULL CHECK (v > 0));
COPY cu FROM stdin;
1	1
1	2
\.
COPY cu FROM stdin;
2	-1
\.
COPY cu FROM stdin;
3	\N
\.
SELECT count(*) FROM cu;
COPY cu FROM stdin;
\.
COPY cu (k) FROM stdin;
\.
SELECT 'done';
